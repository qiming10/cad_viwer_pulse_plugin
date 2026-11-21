#define NOMINMAX
#include "common/ipc_protocol.h"

#include <pulse/commands.h>
#include <pulse/preview.h>
#include <pulse/sdk.hpp>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <list>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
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
    PulseCommandsV1 commands{};
    std::array<PulsePreviewProviderId, kSupportedExtensions.size()> preview_ids{};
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
    ResumeThread(thread.h);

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
    RegisterViewerCommandOptional(*plugin);
    return PULSE_OK;
}
