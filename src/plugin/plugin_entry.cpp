#define NOMINMAX
#include "common/ipc_protocol.h"

#include <pulse/commands.h>
#include <pulse/dispatch.h>
#include <pulse/preview.h>
#include <pulse/preview_viewport.h>
#include <pulse/sdk.hpp>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using pulse::sdk::View;
using namespace pulse_cad;

constexpr std::array<std::string_view, 7> kSupportedExtensions = {
    ".step", ".stp", ".stl", ".iges", ".igs", ".brep", ".brp",
};

constexpr size_t kMaxCacheEntries = 24;
constexpr size_t kMaxCacheBytes = 64u * 1024u * 1024u;
constexpr uint64_t kWorkerTimeoutMs = 25000ull;

std::wstring Utf8ToWide(PulseStringView value) {
    if (!value.data || value.length == 0) {
        return {};
    }
    const int count = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        value.data, static_cast<int>(value.length), nullptr, 0);
    if (count <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        value.data, static_cast<int>(value.length), result.data(), count);
    return result;
}

std::wstring QuoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    for (wchar_t c : arg) {
        if (c == L'"') {
            out += L"\\\"";
        } else {
            out.push_back(c);
        }
    }
    out += L"\"";
    return out;
}

std::filesystem::path LocateWorkerExecutable() {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&LocateWorkerExecutable), &self) || !self) {
        return {};
    }
    std::wstring buf(32768, L'\0');
    const DWORD len = GetModuleFileNameW(self, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) {
        return {};
    }
    buf.resize(len);
    return std::filesystem::path(buf).parent_path() / L"cad_worker.exe";
}

struct CachedBitmap {
    std::string key;
    std::string format;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> pixels;
};

class BitmapLruCache {
public:
    bool Get(const std::string& key, CachedBitmap& out) {
        std::lock_guard lock(mutex_);
        auto it = index_.find(key);
        if (it == index_.end()) {
            return false;
        }
        items_.splice(items_.begin(), items_, it->second);
        out = *it->second;
        return true;
    }

    void Put(CachedBitmap entry) {
        std::lock_guard lock(mutex_);
        const size_t entry_bytes = entry.pixels.size();
        if (entry_bytes == 0 || entry_bytes > kMaxCacheBytes) {
            return;
        }
        auto existing = index_.find(entry.key);
        if (existing != index_.end()) {
            total_bytes_ -= existing->second->pixels.size();
            items_.erase(existing->second);
            index_.erase(existing);
        }
        while (!items_.empty() && (items_.size() >= kMaxCacheEntries || total_bytes_ + entry_bytes > kMaxCacheBytes)) {
            total_bytes_ -= items_.back().pixels.size();
            index_.erase(items_.back().key);
            items_.pop_back();
        }
        items_.push_front(std::move(entry));
        index_[items_.front().key] = items_.begin();
        total_bytes_ += entry_bytes;
    }

    void Clear() {
        std::lock_guard lock(mutex_);
        items_.clear();
        index_.clear();
        total_bytes_ = 0;
    }

private:
    std::mutex mutex_;
    std::list<CachedBitmap> items_;
    std::unordered_map<std::string, std::list<CachedBitmap>::iterator> index_;
    size_t total_bytes_ = 0;
};

struct UniqueHandle {
    HANDLE h = nullptr;
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE v) noexcept : h(v) {}
    ~UniqueHandle() { Reset(); }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& o) noexcept : h(o.h) { o.h = nullptr; }
    UniqueHandle& operator=(UniqueHandle&& o) noexcept {
        if (this != &o) {
            Reset(o.h);
            o.h = nullptr;
        }
        return *this;
    }
    void Reset(HANDLE v = nullptr) noexcept {
        if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
        h = v;
    }
    explicit operator bool() const noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
};

struct PluginInstance {
    pulse::sdk::Host host;
    PulsePreviewV1 preview{};
    PulsePreviewViewportV1 viewport{};
    PulseDispatchV1 dispatch{};
    PulseCommandsV1 commands{};
    std::array<PulsePreviewProviderId, kSupportedExtensions.size()> preview_ids{};
    std::array<PulseViewportProviderId, kSupportedExtensions.size()> viewport_ids{};
    PulseCommandId viewer_command_id = 0;
    std::filesystem::path worker_exe;
    BitmapLruCache cache;
    std::atomic<bool> shutting_down{false};

    explicit PluginInstance(const PulseHostV1& h) : host(h), worker_exe(LocateWorkerExecutable()) {}
};

void ChooseRenderDimensions(uint32_t requested_pixels, uint32_t& out_w, uint32_t& out_h) noexcept {
    // Pulse passes target preview dimension in request->pixels (1..4096).
    // Render 4:3 aspect ratio clamped to [256..1600] so Details pane is fast and Spacebar Quick Preview is crisp.
    const uint32_t long_side = (std::clamp)(requested_pixels, 256u, 1600u);
    out_w = (long_side + 3u) & ~3u;
    out_h = ((out_w * 3u) / 4u + 3u) & ~3u;
    while (static_cast<uint64_t>(out_w) * out_h * 4ull > kMaxBitmapBytes) {
        out_w = (out_w * 3u) / 4u;
        out_h = (out_h * 3u) / 4u;
    }
}

bool LaunchIsolatedRender(
    const std::filesystem::path& worker_exe,
    const std::wstring& input_path,
    uint32_t width,
    uint32_t height,
    const std::atomic<bool>& shutting_down,
    const PulsePreviewRequest& request,
    CachedBitmap& out_bitmap,
    bool& out_cancelled) {
    out_cancelled = false;
    const auto is_cancelled = [&]() noexcept -> bool {
        return shutting_down.load(std::memory_order_acquire) || request.cancelled(request.context) != 0;
    };

    if (is_cancelled()) {
        out_cancelled = true;
        return false;
    }
    if (worker_exe.empty() || !std::filesystem::exists(worker_exe)) {
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    UniqueHandle shm(CreateFileMappingW(
        INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE,
        0, kMaxShmBytes, nullptr));
    if (!shm) {
        return false;
    }

    // Bind child worker to a kill-on-close Job Object so it can never become an orphan process.
    UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    // Restrict inherited handles strictly to our shared memory section using PROC_THREAD_ATTRIBUTE_HANDLE_LIST.
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
        return false;
    }
    struct AttrGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttrGuard() { DeleteProcThreadAttributeList(list); }
    } attr_guard{attr_list};

    HANDLE inherit_list[1] = {shm.h};
    if (!UpdateProcThreadAttribute(
            attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inherit_list, sizeof(inherit_list), nullptr, nullptr)) {
        return false;
    }

    const uint64_t shm_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shm.h));
    std::wstring cmdline = QuoteArg(worker_exe.wstring()) +
        L" --render --shm " + std::to_wstring(shm_val) +
        L" --width " + std::to_wstring(width) +
        L" --height " + std::to_wstring(height) +
        L" --input " + QuoteArg(input_path);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attr_list;

    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(
            worker_exe.c_str(), cmdline.data(),
            nullptr, nullptr, TRUE, flags, nullptr,
            worker_exe.parent_path().c_str(),
            &si.StartupInfo, &pi)) {
        return false;
    }

    UniqueHandle proc(pi.hProcess);
    UniqueHandle thread(pi.hThread);

    if (job) {
        AssignProcessToJobObject(job.h, proc.h);
    }
    if (ResumeThread(thread.h) == static_cast<DWORD>(-1)) {
        TerminateProcess(proc.h, 1);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWorkerTimeoutMs);
    for (;;) {
        const DWORD wait = WaitForSingleObject(proc.h, 20);
        if (wait == WAIT_OBJECT_0) {
            break;
        }
        if (is_cancelled()) {
            out_cancelled = true;
            TerminateProcess(proc.h, 1);
            WaitForSingleObject(proc.h, 500);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            TerminateProcess(proc.h, 2);
            WaitForSingleObject(proc.h, 500);
            return false;
        }
    }

    if (is_cancelled()) {
        out_cancelled = true;
        return false;
    }

    DWORD exit_code = 1;
    if (!GetExitCodeProcess(proc.h, &exit_code) || exit_code != 0) {
        return false;
    }

    void* view = MapViewOfFile(shm.h, FILE_MAP_READ, 0, 0, kMaxShmBytes);
    if (!view) {
        return false;
    }
    struct ViewGuard {
        void* ptr;
        ~ViewGuard() { UnmapViewOfFile(ptr); }
    } view_guard{view};

    const auto* header = static_cast<const CadShmHeader*>(view);
    if (header->magic != kShmMagic ||
        header->version != kShmVersion ||
        header->status != static_cast<uint32_t>(WorkerStatus::Ok) ||
        header->pixel_offset != kShmHeaderBytes ||
        header->byte_count == 0 ||
        header->byte_count > kMaxBitmapBytes ||
        header->width == 0 || header->width > kMaxBitmapDim ||
        header->height == 0 || header->height > kMaxBitmapDim ||
        header->stride < header->width * 4u ||
        static_cast<uint64_t>(header->stride) * header->height != header->byte_count) {
        return false;
    }

    const uint8_t* pixels = static_cast<const uint8_t*>(view) + header->pixel_offset;
    if (!ValidatePremultipliedBgra(pixels, header->width, header->height, header->stride)) {
        return false;
    }

    out_bitmap.width = header->width;
    out_bitmap.height = header->height;
    out_bitmap.stride = header->stride;
    out_bitmap.format = std::string(header->format, strnlen(header->format, sizeof(header->format)));
    out_bitmap.pixels.assign(pixels, pixels + header->byte_count);
    return true;
}

PulseStatus PULSE_CALL PreviewCallback(void* user, const PulsePreviewRequest* request) {
    if (!user || !request || request->size < sizeof(*request) ||
        !request->publish || !request->cancelled ||
        !request->path.data || !request->path.length || request->path.length > 131072u) {
        return PULSE_ERROR_ARGUMENT;
    }
    auto& plugin = *static_cast<PluginInstance*>(user);
    try {
        if (plugin.shutting_down.load(std::memory_order_acquire) || request->cancelled(request->context) != 0) {
            return PULSE_ERROR_STATE;
        }

        const std::wstring wide_path = Utf8ToWide(request->path);
        if (wide_path.empty()) {
            return PULSE_ERROR_ARGUMENT;
        }

        uint32_t target_w = 1024;
        uint32_t target_h = 768;
        ChooseRenderDimensions(request->pixels, target_w, target_h);

        std::string cache_key;
        cache_key.reserve(request->path.length + 64u);
        cache_key.append(request->path.data, request->path.length);
        cache_key.push_back('|');
        cache_key.append(std::to_string(request->modified));
        cache_key.push_back('|');
        cache_key.append(std::to_string(request->size_bytes));
        cache_key.push_back('|');
        cache_key.append(std::to_string(target_w));
        cache_key.push_back('x');
        cache_key.append(std::to_string(target_h));

        CachedBitmap bmp;
        if (!plugin.cache.Get(cache_key, bmp)) {
            bool cancelled = false;
            if (!LaunchIsolatedRender(
                    plugin.worker_exe, wide_path, target_w, target_h,
                    plugin.shutting_down, *request, bmp, cancelled)) {
                return cancelled ? PULSE_ERROR_STATE : PULSE_ERROR_UNAVAILABLE;
            }
            bmp.key = cache_key;
            plugin.cache.Put(bmp);
        }

        if (plugin.shutting_down.load(std::memory_order_acquire) || request->cancelled(request->context) != 0) {
            return PULSE_ERROR_STATE;
        }

        PulsePreviewResult result{};
        result.size = sizeof(result);
        result.kind = PULSE_PREVIEW_BITMAP;
        result.format = View(bmp.format);
        result.width = bmp.width;
        result.height = bmp.height;
        result.stride = bmp.stride;
        result.pixels = bmp.pixels.data();
        result.byte_count = static_cast<uint32_t>(bmp.pixels.size());
        return request->publish(request->context, &result);
    } catch (...) {
        return PULSE_ERROR_INITIALIZATION;
    }
}

void PULSE_CALL InvokeViewerCommand(void* user, PulseCommandId command, const PulseContextSelectionSnapshot* selection) {
    if (!user || !selection || selection->entry_count != 1 || !selection->entries) {
        return;
    }
    auto& plugin = *static_cast<PluginInstance*>(user);
    if (command != plugin.viewer_command_id || plugin.worker_exe.empty()) {
        return;
    }
    try {
        const std::wstring target = Utf8ToWide(selection->entries[0].path);
        if (target.empty()) {
            return;
        }
        std::wstring cmdline = QuoteArg(plugin.worker_exe.wstring()) + L" --viewer --input " + QuoteArg(target);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(
                plugin.worker_exe.c_str(), cmdline.data(),
                nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr,
                plugin.worker_exe.parent_path().c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    } catch (...) {
    }
}

// ---------------------------------------------------------------------------
// DirectComposition 3D Viewport Session (pulse.preview.viewport v1)
// ---------------------------------------------------------------------------
bool ReadExactPipe(HANDLE h, void* dst, size_t bytes) noexcept {
    auto* ptr = static_cast<uint8_t*>(dst);
    size_t offset = 0;
    while (offset < bytes) {
        DWORD chunk = 0;
        const DWORD want = static_cast<DWORD>((std::min)(bytes - offset, static_cast<size_t>(1u << 20)));
        if (!ReadFile(h, ptr + offset, want, &chunk, nullptr) || chunk == 0) {
            return false;
        }
        offset += chunk;
    }
    return true;
}

bool WriteExactPipe(HANDLE h, const void* src, size_t bytes) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(src);
    size_t offset = 0;
    while (offset < bytes) {
        DWORD written = 0;
        const DWORD want = static_cast<DWORD>((std::min)(bytes - offset, static_cast<size_t>(1u << 20)));
        if (!WriteFile(h, ptr + offset, want, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

struct ViewportUiTask {
    VpEvtKind kind = VpEvtKind::Status;
    UniqueHandle surface_handle;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t worker_epoch = 0;
    std::optional<uint64_t> generation;
    uint32_t state_or_cursor = 0;
    std::string text1;
    std::string text2;
};

struct ViewportMessage {
    VpMsgKind kind;
    std::vector<uint8_t> payload;
    std::optional<uint32_t> move_modifiers;
};

struct ViewportSettings {
    VpResizePayload bounds{};
    bool dark = false;
    bool visible = true;
};

struct ViewportWorker {
    UniqueHandle job;
    UniqueHandle process;
    UniqueHandle input;
    UniqueHandle output;
};

struct CadViewportSession : std::enable_shared_from_this<CadViewportSession> {
    PluginInstance* plugin = nullptr;
    PulseViewportHostV1 host{};
    std::mutex write_mutex;
    std::condition_variable write_cv;
    std::deque<ViewportMessage> write_queue;
    ViewportSettings settings;
    // The worker loop owns the handle. UI callbacks only borrow it under write_mutex.
    HANDLE running_worker = nullptr;
    bool worker_requested = true;
    bool writer_stopping = false;
    std::thread writer_thread;
    std::atomic<uint64_t> worker_epoch{1};

    std::atomic<bool> alive{true};
    bool has_esc_state = false;
    bool load_pending = false;
    std::optional<uint64_t> active_generation;

    std::mutex ui_mutex;
    std::deque<ViewportUiTask> ui_queue;
    bool ui_pump_scheduled = false;
    uint64_t pending_dispatch_token = 0;
    std::weak_ptr<CadViewportSession>* pending_dispatch_user = nullptr;

    bool SendMsg(VpMsgKind kind, const void* payload, uint32_t bytes) noexcept {
        try {
            ViewportMessage message{kind, std::vector<uint8_t>(bytes), std::nullopt};
            if (bytes > 0) std::memcpy(message.payload.data(), payload, bytes);
            if (kind == VpMsgKind::Pointer && bytes == sizeof(VpPointerPayload)) {
                const auto& pointer = *static_cast<const VpPointerPayload*>(payload);
                if (pointer.kind == PULSE_VIEWPORT_POINTER_MOVE) message.move_modifiers = pointer.modifiers;
            }
            {
                std::lock_guard lock(write_mutex);
                if (writer_stopping) return false;
                if (kind == VpMsgKind::Resize) settings.bounds = *static_cast<const VpResizePayload*>(payload);
                if (kind == VpMsgKind::SetTheme) settings.dark = static_cast<const VpBoolPayload*>(payload)->value != 0;
                if (kind == VpMsgKind::SetVisible) settings.visible = static_cast<const VpBoolPayload*>(payload)->value != 0;
                if (!worker_requested && kind != VpMsgKind::LoadFile) return false;
                if (!write_queue.empty() && write_queue.back().kind == kind &&
                    (kind == VpMsgKind::Resize || (message.move_modifiers &&
                     message.move_modifiers == write_queue.back().move_modifiers))) {
                    write_queue.back() = std::move(message);
                    return true;
                }
                if (write_queue.size() >= 256u) return false;
                write_queue.push_back(std::move(message));
                if (!worker_requested) {
                    ++worker_epoch;
                    worker_requested = true;
                }
            }
            write_cv.notify_one();
            return true;
        } catch (...) {
            return false;
        }
    }

    static bool WriteMessage(HANDLE pipe, VpMsgKind kind, const void* data, uint32_t size) noexcept {
        const VpPipeHeader hdr{kVpPipeMagic, static_cast<uint32_t>(kind), size, 0u};
        return WriteExactPipe(pipe, &hdr, sizeof(hdr)) && (!size || WriteExactPipe(pipe, data, size));
    }

    void AbortLoad() noexcept {
        {
            std::lock_guard lock(write_mutex);
            ++worker_epoch;
            worker_requested = false;
            write_queue.clear();
            // OCCT and STL loading can block inside the worker without a cancellation point.
            if (running_worker) TerminateProcess(running_worker, 0);
        }
        write_cv.notify_one();
        if (host.detach_surface) host.detach_surface(host.context);
        load_pending = false;
        active_generation.reset();
        has_esc_state = false;
    }

    static void PULSE_CALL PumpUiTasks(void* user) {
        std::unique_ptr<std::weak_ptr<CadViewportSession>> weak_box(
            static_cast<std::weak_ptr<CadViewportSession>*>(user));
        const auto self = weak_box->lock();
        if (!self) return;
        {
            std::lock_guard lock(self->ui_mutex);
            self->pending_dispatch_user = nullptr;
            self->pending_dispatch_token = 0;
        }

        for (;;) {
            std::deque<ViewportUiTask> batch;
            {
                std::lock_guard lock(self->ui_mutex);
                batch.swap(self->ui_queue);
                if (batch.empty()) {
                    self->ui_pump_scheduled = false;
                    return;
                }
            }
            for (auto& task : batch) {
                if (!self->alive.load(std::memory_order_acquire)) return;
                if (task.worker_epoch != self->worker_epoch.load()) continue;
                if (task.generation && task.generation != self->active_generation) continue;
                switch (task.kind) {
                    case VpEvtKind::SurfaceAttached:
                        if (task.surface_handle && self->host.attach_surface) {
                            self->host.attach_surface(
                                self->host.context,
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(task.surface_handle.h)),
                                task.width, task.height);
                        }
                        break;
                    case VpEvtKind::Status:
                        if (task.state_or_cursor == PULSE_VIEWPORT_READY || task.state_or_cursor == PULSE_VIEWPORT_FAILED)
                            self->load_pending = false;
                        if (self->host.set_status) {
                            self->host.set_status(self->host.context, task.state_or_cursor, View(task.text1));
                        }
                        break;
                    case VpEvtKind::Cursor:
                        if (self->host.set_cursor) {
                            self->host.set_cursor(self->host.context, task.state_or_cursor);
                        }
                        break;
                    case VpEvtKind::EscapeState:
                        self->has_esc_state = task.state_or_cursor != 0;
                        break;
                    case VpEvtKind::Footer:
                        if (self->host.set_footer_hint) {
                            self->host.set_footer_hint(self->host.context, View(task.text1), View(task.text2));
                        }
                        break;
                    default:
                        break;
                }
            }
        }
    }

    void EnqueueUiTask(ViewportUiTask task) {
        bool need_post = false;
        {
            std::lock_guard lock(ui_mutex);
            if (!alive.load(std::memory_order_acquire)) return;
            ui_queue.push_back(std::move(task));
            if (!ui_pump_scheduled) {
                ui_pump_scheduled = true;
                need_post = true;
            }
        }
        if (need_post && plugin && plugin->dispatch.post) {
            auto* weak_box = new (std::nothrow) std::weak_ptr<CadViewportSession>(shared_from_this());
            {
                std::lock_guard lock(ui_mutex);
                if (!weak_box) {
                    ui_pump_scheduled = false;
                    return;
                }
                pending_dispatch_user = weak_box;
            }
            uint64_t token = 0;
            const PulseStatus st = plugin->dispatch.post(plugin->dispatch.context, PumpUiTasks, weak_box, &token);
            if (st != PULSE_OK) {
                delete weak_box;
                std::lock_guard lock(ui_mutex);
                ui_pump_scheduled = false;
                pending_dispatch_user = nullptr;
            } else {
                std::lock_guard lock(ui_mutex);
                if (pending_dispatch_user) pending_dispatch_token = token;
            }
        }
    }

    void ReportWorkerExit(uint64_t epoch, const char* error) noexcept {
        {
            std::lock_guard lock(write_mutex);
            if (epoch != worker_epoch.load() || !worker_requested || writer_stopping) return;
            worker_requested = false;
            write_queue.clear();
            if (running_worker) TerminateProcess(running_worker, 1);
        }
        write_cv.notify_one();
        if (error) {
            try {
                ViewportUiTask failed{};
                failed.worker_epoch = epoch;
                failed.state_or_cursor = PULSE_VIEWPORT_FAILED;
                failed.text1 = error;
                EnqueueUiTask(std::move(failed));
            } catch (...) {
            }
        }
    }

    void RunReaderLoop(const ViewportWorker& worker, uint64_t epoch) {
        bool reported_failure = false;
        const auto enqueue = [&](ViewportUiTask task) {
            task.worker_epoch = epoch;
            EnqueueUiTask(std::move(task));
        };
        for (;;) {
            VpPipeHeader hdr{};
            if (!ReadExactPipe(worker.output.h, &hdr, sizeof(hdr))) break;
            if (hdr.magic != kVpPipeMagic || hdr.payload_bytes > kVpMaxPayloadBytes) break;

            std::vector<uint8_t> payload(hdr.payload_bytes);
            if (hdr.payload_bytes > 0 && !ReadExactPipe(worker.output.h, payload.data(), hdr.payload_bytes)) {
                break;
            }

            if (!alive.load(std::memory_order_acquire) || epoch != worker_epoch.load()) break;
            const auto kind = static_cast<VpEvtKind>(hdr.kind);
            if (kind == VpEvtKind::EscapeState) {
                if (payload.size() >= sizeof(VpEscapeStatePayload)) {
                    VpEscapeStatePayload p{};
                    std::memcpy(&p, payload.data(), sizeof(p));
                    ViewportUiTask task{};
                    task.kind = VpEvtKind::EscapeState;
                    task.generation = p.generation;
                    task.state_or_cursor = p.value;
                    enqueue(std::move(task));
                }
                continue;
            }
            if (kind == VpEvtKind::SurfaceAttached && payload.size() >= sizeof(VpSurfacePayload)) {
                VpSurfacePayload p{};
                std::memcpy(&p, payload.data(), sizeof(p));
                HANDLE dup = nullptr;
                if (p.worker_surface_handle != 0 &&
                    DuplicateHandle(worker.process.h,
                        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(p.worker_surface_handle)),
                        GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) && dup) {
                    ViewportUiTask task{};
                    task.kind = VpEvtKind::SurfaceAttached;
                    task.surface_handle.Reset(dup);
                    task.width = p.width;
                    task.height = p.height;
                    enqueue(std::move(task));
                }
            } else if (kind == VpEvtKind::Status && payload.size() >= sizeof(VpStatusHeader)) {
                VpStatusHeader sh{};
                std::memcpy(&sh, payload.data(), sizeof(sh));
                if (payload.size() >= sizeof(sh) + sh.message_bytes) {
                    ViewportUiTask task{};
                    task.kind = VpEvtKind::Status;
                    if (sh.for_load != 0) task.generation = sh.generation;
                    task.state_or_cursor = sh.state;
                    task.text1.assign(reinterpret_cast<const char*>(payload.data() + sizeof(sh)), sh.message_bytes);
                    reported_failure |= sh.for_load == 0 && sh.state == PULSE_VIEWPORT_FAILED;
                    enqueue(std::move(task));
                }
            } else if (kind == VpEvtKind::Cursor && payload.size() >= sizeof(VpCursorPayload)) {
                VpCursorPayload p{};
                std::memcpy(&p, payload.data(), sizeof(p));
                ViewportUiTask task{};
                task.kind = VpEvtKind::Cursor;
                task.state_or_cursor = p.cursor_kind;
                enqueue(std::move(task));
            } else if (kind == VpEvtKind::Footer && payload.size() >= sizeof(VpFooterHeader)) {
                VpFooterHeader fh{};
                std::memcpy(&fh, payload.data(), sizeof(fh));
                if (payload.size() >= sizeof(fh) + fh.status_bytes + fh.hint_bytes) {
                    ViewportUiTask task{};
                    task.kind = VpEvtKind::Footer;
                    task.generation = fh.generation;
                    task.text1.assign(reinterpret_cast<const char*>(payload.data() + sizeof(fh)), fh.status_bytes);
                    task.text2.assign(reinterpret_cast<const char*>(payload.data() + sizeof(fh) + fh.status_bytes), fh.hint_bytes);
                    enqueue(std::move(task));
                }
            }
        }
        ReportWorkerExit(epoch, reported_failure ? nullptr : "3D 渲染进程已退出");
    }

    ViewportWorker LaunchWorker(const ViewportSettings& config) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE h2w_read = nullptr, h2w_write = nullptr;
        HANDLE w2h_read = nullptr, w2h_write = nullptr;
        if (!CreatePipe(&h2w_read, &h2w_write, &sa, 64 * 1024) ||
            !CreatePipe(&w2h_read, &w2h_write, &sa, 64 * 1024)) {
            if (h2w_read) CloseHandle(h2w_read);
            if (h2w_write) CloseHandle(h2w_write);
            if (w2h_read) CloseHandle(w2h_read);
            if (w2h_write) CloseHandle(w2h_write);
            return {};
        }
        UniqueHandle child_in(h2w_read);
        UniqueHandle parent_out(h2w_write);
        UniqueHandle parent_in(w2h_read);
        UniqueHandle child_out(w2h_write);

        // Parent ends must not be inherited.
        SetHandleInformation(parent_out.h, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(parent_in.h, HANDLE_FLAG_INHERIT, 0);

        UniqueHandle job_obj(CreateJobObjectW(nullptr, nullptr));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!job_obj || !SetInformationJobObject(job_obj.h, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) return {};

        SIZE_T attr_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<uint8_t> attr_buf(attr_size);
        auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
            return {};
        }
        struct AttrGuard {
            LPPROC_THREAD_ATTRIBUTE_LIST list;
            ~AttrGuard() { DeleteProcThreadAttributeList(list); }
        } attr_guard{attr_list};

        HANDLE inherit_list[2] = {child_in.h, child_out.h};
        if (!UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherit_list, sizeof(inherit_list), nullptr, nullptr)) {
            return {};
        }

        wchar_t dpi_buf[32]{};
        swprintf_s(dpi_buf, L"%.3f", static_cast<double>(config.bounds.dpi_scale));
        std::wstring cmdline = QuoteArg(plugin->worker_exe.wstring()) +
            L" --viewport" +
            L" --pipe-in " + std::to_wstring(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(child_in.h))) +
            L" --pipe-out " + std::to_wstring(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(child_out.h))) +
            L" --width " + std::to_wstring(config.bounds.width) +
            L" --height " + std::to_wstring(config.bounds.height) +
            L" --dpi " + dpi_buf +
            L" --dark " + (config.dark ? L"1" : L"0");

        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.lpAttributeList = attr_list;

        PROCESS_INFORMATION pi{};
        const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
        if (!CreateProcessW(
                plugin->worker_exe.c_str(), cmdline.data(),
                nullptr, nullptr, TRUE, flags, nullptr,
                plugin->worker_exe.parent_path().c_str(),
                &si.StartupInfo, &pi)) {
            return {};
        }
        UniqueHandle proc(pi.hProcess);
        UniqueHandle thread(pi.hThread);
        if (!AssignProcessToJobObject(job_obj.h, proc.h) || ResumeThread(thread.h) == static_cast<DWORD>(-1)) {
            TerminateProcess(proc.h, 1);
            return {};
        }

        return {std::move(job_obj), std::move(proc), std::move(parent_out), std::move(parent_in)};
    }

    void RunWorkerLoop() {
        for (;;) {
            ViewportSettings config;
            uint64_t epoch;
            {
                std::unique_lock lock(write_mutex);
                write_cv.wait(lock, [&] { return writer_stopping || worker_requested; });
                if (writer_stopping) return;
                config = settings;
                epoch = worker_epoch.load();
            }
            ViewportWorker worker;
            std::thread reader;
            try {
                worker = LaunchWorker(config);
                if (!worker.process) {
                    ReportWorkerExit(epoch, "无法启动 3D 渲染进程");
                    continue;
                }
                {
                    std::lock_guard lock(write_mutex);
                    if (writer_stopping || epoch != worker_epoch.load()) continue;
                    running_worker = worker.process.h;
                }
                reader = std::thread([&, epoch] {
                    try {
                        RunReaderLoop(worker, epoch);
                    } catch (...) {
                        ReportWorkerExit(epoch, "无法接收 3D 预览数据");
                    }
                });

                const VpBoolPayload hidden{0u, 0u};
                bool writable = config.visible || WriteMessage(worker.input.h, VpMsgKind::SetVisible, &hidden, sizeof(hidden));
                while (writable) {
                    ViewportMessage message{};
                    {
                        std::unique_lock lock(write_mutex);
                        const auto retired = [&] { return writer_stopping || !worker_requested || epoch != worker_epoch.load(); };
                        write_cv.wait(lock, [&] { return retired() || !write_queue.empty(); });
                        if (retired()) break;
                        message = std::move(write_queue.front());
                        write_queue.pop_front();
                    }
                    writable = WriteMessage(worker.input.h, message.kind, message.payload.data(),
                        static_cast<uint32_t>(message.payload.size()));
                }
            } catch (...) {
                if (!reader.joinable()) ReportWorkerExit(epoch, "无法启动 3D 渲染进程");
            }
            {
                std::lock_guard lock(write_mutex);
                running_worker = nullptr;
            }
            if (worker.process) TerminateProcess(worker.process.h, 0);
            if (reader.joinable()) reader.join();
        }
    }

    void Shutdown() noexcept {
        if (!alive.exchange(false, std::memory_order_acq_rel)) return;
        {
            std::lock_guard lock(write_mutex);
            writer_stopping = true;
            write_queue.clear();
            if (running_worker) TerminateProcess(running_worker, 0);
        }
        write_cv.notify_one();
        if (writer_thread.joinable()) writer_thread.join();
        uint64_t token = 0;
        std::weak_ptr<CadViewportSession>* user = nullptr;
        {
            std::lock_guard lock(ui_mutex);
            token = pending_dispatch_token;
            user = pending_dispatch_user;
            pending_dispatch_token = 0;
            pending_dispatch_user = nullptr;
            ui_queue.clear();
        }
        if (token != 0 && plugin && plugin->dispatch.cancel &&
            plugin->dispatch.cancel(plugin->dispatch.context, token) == PULSE_OK) {
            delete user;
        }
    }
};

struct ViewportSessionHandle {
    std::shared_ptr<CadViewportSession> session;
};

PulseStatus PULSE_CALL ViewportCreateSession(void* user, const PulseViewportSessionInit* init, void** out_session) {
    if (!user || !init || !out_session || init->size < sizeof(*init)) {
        return PULSE_ERROR_ARGUMENT;
    }
    *out_session = nullptr;
    auto& plugin = *static_cast<PluginInstance*>(user);
    if (plugin.shutting_down.load(std::memory_order_acquire) || !plugin.dispatch.post) {
        return PULSE_ERROR_UNAVAILABLE;
    }
    std::shared_ptr<CadViewportSession> session;
    try {
        auto handle = std::make_unique<ViewportSessionHandle>();
        session = std::make_shared<CadViewportSession>();
        session->plugin = &plugin;
        session->host = init->host;
        if (plugin.worker_exe.empty() || !std::filesystem::exists(plugin.worker_exe)) {
            return PULSE_ERROR_INITIALIZATION;
        }
        const float dpi = std::isfinite(init->dpi_scale) ? init->dpi_scale : 1.0f;
        session->settings = {{init->width, init->height, dpi, 0u}, init->dark_theme != 0};
        session->writer_thread = std::thread([self = session] { self->RunWorkerLoop(); });
        handle->session = std::move(session);
        *out_session = handle.release();
        return PULSE_OK;
    } catch (...) {
        if (session) session->Shutdown();
        return PULSE_ERROR_INITIALIZATION;
    }
}

PulseStatus PULSE_CALL ViewportLoadFile(void* ptr, const PulseViewportFile* file) {
    if (!ptr || !file || file->size < sizeof(*file) || !file->path.data || file->path.length == 0 ||
        file->path.length > kVpMaxPayloadBytes - sizeof(VpLoadFileHeader) ||
        std::memchr(file->path.data, '\0', file->path.length)) {
        return PULSE_ERROR_ARGUMENT;
    }
    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    if (!session.alive.load(std::memory_order_acquire)) return PULSE_ERROR_STATE;
    try {
        std::vector<uint8_t> buf(sizeof(VpLoadFileHeader) + file->path.length);
        VpLoadFileHeader hdr{file->generation, file->path.length, 0u};
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        std::memcpy(buf.data() + sizeof(hdr), file->path.data, file->path.length);
        if (session.load_pending) session.AbortLoad();
        if (!session.SendMsg(VpMsgKind::LoadFile, buf.data(), static_cast<uint32_t>(buf.size()))) return PULSE_ERROR_STATE;
        session.active_generation = file->generation;
        session.load_pending = true;
        session.has_esc_state = false;
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_INITIALIZATION;
    }
}

void PULSE_CALL ViewportCancelLoad(void* ptr, uint64_t generation) {
    if (!ptr) return;
    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    if (session.active_generation != generation) return;
    if (session.load_pending) {
        session.AbortLoad();
        return;
    }
    session.active_generation.reset();
    session.has_esc_state = false;
    VpCancelLoadPayload p{generation};
    session.SendMsg(VpMsgKind::CancelLoad, &p, sizeof(p));
}

void PULSE_CALL ViewportResize(void* ptr, uint32_t width, uint32_t height, float dpi_scale) {
    if (!ptr) return;
    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    VpResizePayload p{width, height, std::isfinite(dpi_scale) ? dpi_scale : 1.0f, 0u};
    session.SendMsg(VpMsgKind::Resize, &p, sizeof(p));
}

void PULSE_CALL ViewportSetTheme(void* ptr, uint32_t dark_theme) {
    if (!ptr) return;
    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    VpBoolPayload p{dark_theme ? 1u : 0u, 0u};
    session.SendMsg(VpMsgKind::SetTheme, &p, sizeof(p));
}

void PULSE_CALL ViewportSetVisible(void* ptr, uint32_t visible) {
    if (!ptr) return;
    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    VpBoolPayload p{visible ? 1u : 0u, 0u};
    session.SendMsg(VpMsgKind::SetVisible, &p, sizeof(p));
}

uint32_t PULSE_CALL ViewportOnPointer(void* ptr, const PulseViewportPointerEvent* event) {
    if (!ptr || !event || event->size < sizeof(*event)) return 0u;
    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    VpPointerPayload p{event->kind, event->button, event->modifiers, event->x, event->y, event->wheel_delta};
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !session.SendMsg(VpMsgKind::Pointer, &p, sizeof(p))) {
        return event->kind == PULSE_VIEWPORT_POINTER_UP ? PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE : 0u;
    }
    switch (event->kind) {
        case PULSE_VIEWPORT_POINTER_DOWN:
            if (event->button == PULSE_VIEWPORT_BUTTON_LEFT ||
                event->button == PULSE_VIEWPORT_BUTTON_RIGHT ||
                event->button == PULSE_VIEWPORT_BUTTON_MIDDLE) {
                return PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_CAPTURE;
            }
            return 0u;
        case PULSE_VIEWPORT_POINTER_UP:
            if (event->button == PULSE_VIEWPORT_BUTTON_LEFT ||
                event->button == PULSE_VIEWPORT_BUTTON_RIGHT ||
                event->button == PULSE_VIEWPORT_BUTTON_MIDDLE) {
                const bool any_button_held = (event->modifiers &
                    (PULSE_VIEWPORT_MOD_LBUTTON | PULSE_VIEWPORT_MOD_RBUTTON | PULSE_VIEWPORT_MOD_MBUTTON)) != 0;
                return any_button_held ? PULSE_VIEWPORT_EVENT_HANDLED :
                    PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE;
            }
            return 0u;
        case PULSE_VIEWPORT_POINTER_DBLCLK:
        case PULSE_VIEWPORT_POINTER_MOVE:
        case PULSE_VIEWPORT_POINTER_WHEEL:
            return PULSE_VIEWPORT_EVENT_HANDLED;
        default:
            return 0u;
    }
}

uint32_t PULSE_CALL ViewportOnKey(void* ptr, const PulseViewportKeyEvent* event) {
    if (!ptr || !event || event->size < sizeof(*event)) return 0u;
    if (event->kind != PULSE_VIEWPORT_KEY_DOWN) return 0u;
    if ((event->modifiers & (PULSE_VIEWPORT_MOD_CTRL | PULSE_VIEWPORT_MOD_ALT)) != 0) return 0u;

    auto& session = *static_cast<ViewportSessionHandle*>(ptr)->session;
    const uint32_t vk = event->vk;
    bool handled = false;
    if (vk == VK_ESCAPE) {
        if (session.has_esc_state) {
            session.has_esc_state = false;
            handled = true;
        }
    } else if ((vk >= '0' && vk <= '7') || (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD7) ||
               vk == 'R' || vk == 'W' || vk == 'E' || vk == 'B' || vk == 'H' ||
               (vk == 'T' && (event->modifiers & PULSE_VIEWPORT_MOD_SHIFT) != 0) ||
               vk == 'X' || vk == 'Y' || vk == 'Z' ||
               vk == VK_OEM_PLUS || vk == VK_ADD || vk == VK_OEM_MINUS || vk == VK_SUBTRACT) {
        handled = true;
    }
    if (!handled) return 0u;

    VpKeyPayload p{event->kind, event->vk, event->modifiers, event->repeat};
    return session.SendMsg(VpMsgKind::Key, &p, sizeof(p)) ? 1u : 0u;
}

void PULSE_CALL ViewportDestroySession(void* ptr) {
    if (!ptr) return;
    auto* handle = static_cast<ViewportSessionHandle*>(ptr);
    if (handle->session) {
        handle->session->Shutdown();
    }
    delete handle;
}

void RegisterViewportProvidersOptional(PluginInstance& plugin) {
    if (plugin.host.Query(PULSE_DISPATCH_INTERFACE, PULSE_DISPATCH_VERSION, plugin.dispatch) != PULSE_OK) {
        return;
    }
    if (plugin.host.Query(PULSE_PREVIEW_VIEWPORT_INTERFACE_NAME, PULSE_PREVIEW_VIEWPORT_VERSION_1, plugin.viewport) != PULSE_OK) {
        return;
    }
    PulsePreviewViewportProvider provider{};
    provider.size = sizeof(provider);
    provider.user = &plugin;
    provider.create_session = ViewportCreateSession;
    provider.load_file = ViewportLoadFile;
    provider.cancel_load = ViewportCancelLoad;
    provider.resize = ViewportResize;
    provider.set_theme = ViewportSetTheme;
    provider.set_visible = ViewportSetVisible;
    provider.on_pointer = ViewportOnPointer;
    provider.on_key = ViewportOnKey;
    provider.destroy_session = ViewportDestroySession;

    for (size_t i = 0; i < kSupportedExtensions.size(); ++i) {
        provider.extension = View(kSupportedExtensions[i]);
        plugin.viewport.register_provider(plugin.viewport.context, &provider, &plugin.viewport_ids[i]);
    }
}

PulseStatus PULSE_CALL Activate(void*) {
    return PULSE_OK;
}

void PULSE_CALL Deactivate(void* user) {
    if (!user) return;
    auto& plugin = *static_cast<PluginInstance*>(user);
    plugin.cache.Clear();
}

void PULSE_CALL Destroy(void* user) {
    if (!user) return;
    auto* plugin = static_cast<PluginInstance*>(user);
    plugin->shutting_down.store(true, std::memory_order_release);

    if (plugin->commands.unregister_command && plugin->viewer_command_id) {
        plugin->commands.unregister_command(plugin->commands.context, plugin->viewer_command_id);
        plugin->viewer_command_id = 0;
    }
    if (plugin->viewport.unregister_provider) {
        for (auto& id : plugin->viewport_ids) {
            if (id) {
                plugin->viewport.unregister_provider(plugin->viewport.context, id);
                id = 0;
            }
        }
    }
    if (plugin->preview.unregister_provider) {
        for (auto& id : plugin->preview_ids) {
            if (id) {
                // unregister_provider immediately retires the provider and cancels active work.
                // Host retains DLL until every active callback returns before calling Destroy.
                plugin->preview.unregister_provider(plugin->preview.context, id);
                id = 0;
            }
        }
    }
    delete plugin;
}

PulseStatus RegisterProviders(PluginInstance& plugin) {
    if (plugin.host.Query(PULSE_PREVIEW_INTERFACE_NAME, PULSE_PREVIEW_VERSION_1, plugin.preview) != PULSE_OK) {
        return PULSE_ERROR_UNAVAILABLE;
    }
    PulsePreviewProvider provider{};
    provider.size = sizeof(provider);
    provider.callback = PreviewCallback;
    provider.user = &plugin;

    for (size_t i = 0; i < kSupportedExtensions.size(); ++i) {
        provider.extension = View(kSupportedExtensions[i]);
        const PulseStatus st = plugin.preview.register_provider(
            plugin.preview.context, &provider, &plugin.preview_ids[i]);
        if (st != PULSE_OK) {
            return st;
        }
    }
    return PULSE_OK;
}

void RegisterViewerCommandOptional(PluginInstance& plugin) {
    if (plugin.host.Query(PULSE_COMMANDS_INTERFACE_NAME, PULSE_COMMANDS_VERSION_1, plugin.commands) != PULSE_OK) {
        return;
    }
    std::array<PulseStringView, kSupportedExtensions.size()> ext_views{};
    for (size_t i = 0; i < kSupportedExtensions.size(); ++i) {
        ext_views[i] = View(kSupportedExtensions[i]);
    }
    PulseCommandDescriptor desc{};
    desc.size = sizeof(desc);
    desc.id = View("open-cad-3d-viewer");
    desc.title = View("3D 交互查看 CAD 模型");
    desc.icon = PULSE_COMMAND_ICON_DEFAULT;
    desc.kinds = PULSE_COMMAND_FILES;
    desc.min_selection = 1;
    desc.max_selection = 1;
    desc.extensions = ext_views.data();
    desc.extension_count = static_cast<uint32_t>(ext_views.size());
    desc.exclude_extensions = 0;
    desc.virtual_key = '3';
    desc.modifiers = PULSE_COMMAND_CTRL | PULSE_COMMAND_ALT;
    desc.invoke = InvokeViewerCommand;
    desc.user = &plugin;
    plugin.commands.register_command(plugin.commands.context, &desc, &plugin.viewer_command_id);
}

} // namespace

PULSE_PLUGIN_SDK_PREVIEW()

extern "C" __declspec(dllexport) PulseStatus PULSE_CALL PulsePluginEntryV1(
    const PulseHostV1* host,
    PulsePluginV1* out) {
    if (!host || !out || host->size < sizeof(*host) || out->size < sizeof(*out) ||
        host->version != PULSE_ABI_VERSION_1 || out->version != PULSE_ABI_VERSION_1) {
        return PULSE_ERROR_ABI;
    }
    auto* plugin = new (std::nothrow) PluginInstance(*host);
    if (!plugin) {
        return PULSE_ERROR_INITIALIZATION;
    }
    *out = {sizeof(*out), PULSE_ABI_VERSION_1, plugin, Activate, Deactivate, Destroy};

    const PulseStatus status = RegisterProviders(*plugin);
    if (status != PULSE_OK) {
        return status;
    }
    RegisterViewportProvidersOptional(*plugin);
    RegisterViewerCommandOptional(*plugin);
    return PULSE_OK;
}
