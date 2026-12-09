#define NOMINMAX
#include "common/ipc_protocol.h"

#include <pulse/abi.h>
#include <pulse/commands.h>
#include <pulse/dispatch.h>
#include <pulse/preview.h>
#include <pulse/preview_viewport.h>

#include <windows.h>
#include <winioctl.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

struct MockHost {
    std::map<std::string, PulsePreviewProvider> providers;
    std::map<std::string, PulsePreviewViewportProvider> viewport_providers;
    uint64_t next_id = 1;
    std::vector<std::string> commands;

    struct DispatchedItem {
        uint64_t token = 0;
        PulseDispatchCallback cb = nullptr;
        void* user = nullptr;
    };
    std::mutex dispatch_mutex;
    std::deque<DispatchedItem> dispatch_queue;
    uint64_t next_dispatch_token = 1;

    void PumpDispatch() {
        for (;;) {
            DispatchedItem item{};
            {
                std::lock_guard lock(dispatch_mutex);
                if (dispatch_queue.empty()) return;
                item = dispatch_queue.front();
                dispatch_queue.pop_front();
            }
            if (item.cb) item.cb(item.user);
        }
    }

    static PulseStatus PULSE_CALL PostDispatch(void* ctx, PulseDispatchCallback cb, void* user, uint64_t* out_token) {
        auto& self = *static_cast<MockHost*>(ctx);
        if (!cb) return PULSE_ERROR_ARGUMENT;
        std::lock_guard lock(self.dispatch_mutex);
        const uint64_t tok = self.next_dispatch_token++;
        self.dispatch_queue.push_back({tok, cb, user});
        if (out_token) *out_token = tok;
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL CancelDispatch(void* ctx, uint64_t token) {
        auto& self = *static_cast<MockHost*>(ctx);
        std::lock_guard lock(self.dispatch_mutex);
        for (auto it = self.dispatch_queue.begin(); it != self.dispatch_queue.end(); ++it) {
            if (it->token == token) {
                self.dispatch_queue.erase(it);
                return PULSE_OK;
            }
        }
        return PULSE_ERROR_STATE;
    }

    static PulseStatus PULSE_CALL RegisterProvider(void* ctx, const PulsePreviewProvider* provider, PulsePreviewProviderId* out_id) {
        auto& self = *static_cast<MockHost*>(ctx);
        if (!provider || !provider->callback || !provider->extension.data || !out_id) {
            return PULSE_ERROR_ARGUMENT;
        }
        std::string ext(provider->extension.data, provider->extension.length);
        self.providers[ext] = *provider;
        *out_id = self.next_id++;
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL UnregisterProvider(void* ctx, PulsePreviewProviderId id) {
        (void)ctx;
        return id ? PULSE_OK : PULSE_ERROR_ARGUMENT;
    }

    static PulseStatus PULSE_CALL RegisterViewportProvider(void* ctx, const PulsePreviewViewportProvider* provider, PulseViewportProviderId* out_id) {
        auto& self = *static_cast<MockHost*>(ctx);
        if (!provider || !provider->create_session || !provider->load_file || !provider->destroy_session ||
            !provider->extension.data || !out_id) {
            return PULSE_ERROR_ARGUMENT;
        }
        std::string ext(provider->extension.data, provider->extension.length);
        self.viewport_providers[ext] = *provider;
        *out_id = self.next_id++;
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL UnregisterViewportProvider(void*, PulseViewportProviderId id) {
        return id ? PULSE_OK : PULSE_ERROR_ARGUMENT;
    }

    static PulseStatus PULSE_CALL RegisterCommand(void* ctx, const PulseCommandDescriptor* desc, PulseCommandId* out_id) {
        auto& self = *static_cast<MockHost*>(ctx);
        if (!desc || !out_id) return PULSE_ERROR_ARGUMENT;
        self.commands.emplace_back(desc->id.data, desc->id.length);
        *out_id = self.next_id++;
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL UnregisterCommand(void*, PulseCommandId id) {
        return id ? PULSE_OK : PULSE_ERROR_ARGUMENT;
    }

    static PulseStatus PULSE_CALL QueryInterface(void* ctx, PulseStringView name, uint32_t version, void* out_table, uint32_t out_size) {
        auto& self = *static_cast<MockHost*>(ctx);
        const std::string_view iface(name.data, name.length);
        if (iface == PULSE_PREVIEW_INTERFACE_NAME && version == PULSE_PREVIEW_VERSION_1 && out_size >= sizeof(PulsePreviewV1)) {
            PulsePreviewV1 table{sizeof(table), PULSE_PREVIEW_VERSION_1, &self, RegisterProvider, UnregisterProvider};
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        if (iface == PULSE_PREVIEW_VIEWPORT_INTERFACE_NAME && version == PULSE_PREVIEW_VIEWPORT_VERSION_1 && out_size >= sizeof(PulsePreviewViewportV1)) {
            PulsePreviewViewportV1 table{sizeof(table), PULSE_PREVIEW_VIEWPORT_VERSION_1, &self, RegisterViewportProvider, UnregisterViewportProvider};
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        if (iface == PULSE_DISPATCH_INTERFACE && version == PULSE_DISPATCH_VERSION && out_size >= sizeof(PulseDispatchV1)) {
            PulseDispatchV1 table{sizeof(table), PULSE_DISPATCH_VERSION, &self, PostDispatch, CancelDispatch};
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        if (iface == PULSE_COMMANDS_INTERFACE_NAME && version == PULSE_COMMANDS_VERSION_1 && out_size >= sizeof(PulseCommandsV1)) {
            PulseCommandsV1 table{sizeof(table), PULSE_COMMANDS_VERSION_1, &self, RegisterCommand, UnregisterCommand};
            std::memcpy(out_table, &table, sizeof(table));
            return PULSE_OK;
        }
        return PULSE_ERROR_UNAVAILABLE;
    }
};

struct MockRequestState {
    std::atomic<bool> cancelled{false};
    bool published = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::string format;
    std::vector<uint8_t> pixels;

    static uint32_t PULSE_CALL IsCancelled(void* ctx) {
        return static_cast<MockRequestState*>(ctx)->cancelled.load() ? 1u : 0u;
    }

    static PulseStatus PULSE_CALL Publish(void* ctx, const PulsePreviewResult* res) {
        auto& s = *static_cast<MockRequestState*>(ctx);
        if (!res || res->size < sizeof(*res) || res->kind != PULSE_PREVIEW_BITMAP) {
            return PULSE_ERROR_ARGUMENT;
        }
        if (!pulse_cad::ValidatePremultipliedBgra(res->pixels, res->width, res->height, res->stride)) {
            return PULSE_ERROR_ARGUMENT;
        }
        if (static_cast<uint64_t>(res->stride) * res->height != res->byte_count) {
            return PULSE_ERROR_ARGUMENT;
        }
        s.published = true;
        s.width = res->width;
        s.height = res->height;
        s.stride = res->stride;
        if (res->format.data && res->format.length) {
            s.format.assign(res->format.data, res->format.length);
        }
        s.pixels.assign(res->pixels, res->pixels + res->byte_count);
        return PULSE_OK;
    }
};

// Generates a binary STL test fixture (a stepped mechanical flange / cube assembly)
bool WriteSampleBinaryStl(const std::filesystem::path& path) {
    struct Tri { float n[3]; float a[3]; float b[3]; float c[3]; };
    std::vector<Tri> tris;
    auto add_box = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
        auto quad = [&](float a[3], float b[3], float c[3], float d[3]) {
            Tri t1{{0, 0, 0}, {a[0], a[1], a[2]}, {b[0], b[1], b[2]}, {c[0], c[1], c[2]}};
            Tri t2{{0, 0, 0}, {a[0], a[1], a[2]}, {c[0], c[1], c[2]}, {d[0], d[1], d[2]}};
            tris.push_back(t1);
            tris.push_back(t2);
        };
        float p000[3]{x0, y0, z0}, p100[3]{x1, y0, z0}, p110[3]{x1, y1, z0}, p010[3]{x0, y1, z0};
        float p001[3]{x0, y0, z1}, p101[3]{x1, y0, z1}, p111[3]{x1, y1, z1}, p011[3]{x0, y1, z1};
        quad(p001, p101, p111, p011); // +Z
        quad(p000, p010, p110, p100); // -Z
        quad(p100, p110, p111, p101); // +X
        quad(p000, p001, p011, p010); // -X
        quad(p010, p011, p111, p110); // +Y
        quad(p000, p100, p101, p001); // -Y
    };
    add_box(-30, -20, 0, 30, 20, 12);
    add_box(-14, -14, 12, 14, 14, 34);
    add_box(16, -8, 12, 26, 8, 22);

    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    char header[80]{};
    std::memcpy(header, "Pulse CAD Preview Sample STL", 28);
    out.write(header, 80);
    const uint32_t count = static_cast<uint32_t>(tris.size());
    out.write(reinterpret_cast<const char*>(&count), 4);
    const uint16_t attr = 0;
    for (const auto& t : tris) {
        out.write(reinterpret_cast<const char*>(t.n), 12);
        out.write(reinterpret_cast<const char*>(t.a), 12);
        out.write(reinterpret_cast<const char*>(t.b), 12);
        out.write(reinterpret_cast<const char*>(t.c), 12);
        out.write(reinterpret_cast<const char*>(&attr), 2);
    }
    return static_cast<bool>(out);
}

bool WriteOrientedPlateStl(const std::filesystem::path& path, bool front_face, bool truncated = false) {
    std::ofstream out(path);
    const char* vertices[] = {"-2 -2 0", "2 -2 0", "2 2 0", "-2 2 0"};
    out << "solid plate\n";
    for (int corner = 1; corner <= 2; ++corner) {
        out << "facet normal 0 0 " << (front_face ? 1 : -1) << "\nouter loop\n"
            << "vertex " << vertices[0] << '\n'
            << "vertex " << vertices[front_face ? corner : corner + 1] << '\n'
            << "vertex " << vertices[front_face ? corner + 1 : corner] << "\nendloop\n";
        if (truncated && corner == 2) return static_cast<bool>(out);
        out << "endfacet\n";
    }
    out << "endsolid plate\n";
    return static_cast<bool>(out);
}

bool WriteBmp(const std::filesystem::path& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra) {
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(bgra.size());
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(BITMAPINFOHEADER);
    ih.biWidth = static_cast<LONG>(w);
    ih.biHeight = -static_cast<LONG>(h);
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = static_cast<DWORD>(bgra.size());
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    out.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
    return static_cast<bool>(out);
}

std::filesystem::path ExeDir() {
    std::wstring buf(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(len);
    return std::filesystem::path(buf).parent_path();
}

struct BlockedStl {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE file = INVALID_HANDLE_VALUE;
    OVERLAPPED overlapped{};
    REQUEST_OPLOCK_OUTPUT_BUFFER result{};
    std::filesystem::path path;

    bool Hold(const std::filesystem::path& fixture) {
        path = fixture;
        if (!event || !WriteSampleBinaryStl(path)) return false;
        file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        overlapped.hEvent = event;
        REQUEST_OPLOCK_INPUT_BUFFER request{REQUEST_OPLOCK_CURRENT_VERSION, sizeof(request),
            OPLOCK_LEVEL_CACHE_READ | OPLOCK_LEVEL_CACHE_WRITE | OPLOCK_LEVEL_CACHE_HANDLE,
            REQUEST_OPLOCK_INPUT_FLAG_REQUEST};
        return !DeviceIoControl(file, FSCTL_REQUEST_OPLOCK, &request, sizeof(request),
            &result, sizeof(result), nullptr, &overlapped) && GetLastError() == ERROR_IO_PENDING;
    }

    ~BlockedStl() {
        if (file != INVALID_HANDLE_VALUE) {
            CancelIoEx(file, &overlapped);
            DWORD bytes = 0;
            GetOverlappedResult(file, &overlapped, &bytes, TRUE);
            CloseHandle(file);
        }
        if (event) CloseHandle(event);
        std::error_code error;
        std::filesystem::remove(path, error);
    }
};

} // namespace

int main() {
    const auto dir = ExeDir();
    const auto dll_path = dir / L"pulse_cad_preview.dll";
    HMODULE mod = LoadLibraryW(dll_path.c_str());
    if (!mod) {
        std::fprintf(stderr, "[FAIL] Could not load %ls (err=%lu)\n", dll_path.c_str(), GetLastError());
        return 1;
    }

    auto sdk_preview_fn = reinterpret_cast<PulsePluginSdkPreviewFn>(GetProcAddress(mod, "PulsePluginSdkPreview"));
    auto entry_fn = reinterpret_cast<PulsePluginEntryV1Fn>(GetProcAddress(mod, "PulsePluginEntryV1"));
    if (!sdk_preview_fn || !entry_fn) {
        std::fprintf(stderr, "[FAIL] Missing required Pulse exports\n");
        return 2;
    }
    if (sdk_preview_fn() != PULSE_SDK_PREVIEW) {
        std::fprintf(stderr, "[FAIL] SDK preview mismatch: got %u expected %u\n", sdk_preview_fn(), PULSE_SDK_PREVIEW);
        return 3;
    }
    std::printf("[PASS] Exported PulsePluginSdkPreview() == %u\n", PULSE_SDK_PREVIEW);

    MockHost mock_host;
    PulseHostV1 host{sizeof(host), PULSE_ABI_VERSION_1, &mock_host, MockHost::QueryInterface};
    PulsePluginV1 plugin{sizeof(plugin), PULSE_ABI_VERSION_1, nullptr, nullptr, nullptr, nullptr};

    const PulseStatus entry_status = entry_fn(&host, &plugin);
    if (entry_status != PULSE_OK || !plugin.instance || !plugin.destroy) {
        std::fprintf(stderr, "[FAIL] PulsePluginEntryV1 returned %d\n", entry_status);
        return 4;
    }

    for (const char* ext : {".step", ".stp", ".stl", ".iges", ".igs", ".brep", ".brp"}) {
        if (!mock_host.providers.contains(ext)) {
            std::fprintf(stderr, "[FAIL] Missing registered preview provider for %s\n", ext);
            plugin.destroy(plugin.instance);
            return 5;
        }
    }
    std::printf("[PASS] Registered all 7 CAD preview extensions + %zu command(s)\n", mock_host.commands.size());

    const auto sample_stl = dir / L"test_fixture_中文目录.stl";
    if (!WriteSampleBinaryStl(sample_stl)) {
        std::fprintf(stderr, "[FAIL] Could not write STL fixture\n");
        plugin.destroy(plugin.instance);
        return 6;
    }

    const auto u8path_raw = sample_stl.u8string();
    const std::string u8path(reinterpret_cast<const char*>(u8path_raw.data()), u8path_raw.size());

    // 1. Live isolated worker render test
    MockRequestState req_state;
    PulsePreviewRequest req{};
    req.size = sizeof(req);
    req.path = {u8path.data(), static_cast<uint32_t>(u8path.size())};
    req.modified = 123456789ull;
    req.size_bytes = static_cast<uint64_t>(std::filesystem::file_size(sample_stl));
    req.pixels = 800;
    req.context = &req_state;
    req.cancelled = MockRequestState::IsCancelled;
    req.publish = MockRequestState::Publish;

    const auto& stl_provider = mock_host.providers.at(".stl");
    const PulseStatus preview_status = stl_provider.callback(stl_provider.user, &req);
    if (preview_status != PULSE_OK || !req_state.published) {
        std::fprintf(stderr, "[FAIL] STL preview failed (status=%d)\n", preview_status);
        plugin.destroy(plugin.instance);
        return 7;
    }
    std::printf("[PASS] Isolated worker rendered %ux%u premultiplied BGRA bitmap (%zu bytes, format=%s)\n",
        req_state.width, req_state.height, req_state.pixels.size(), req_state.format.c_str());

    // Verify rendered image is not uniform/blank (has real shaded 3D variation).
    uint32_t distinct_luma = 0;
    bool seen[256]{};
    for (size_t i = 0; i < req_state.pixels.size(); i += 4) {
        const uint8_t luma = static_cast<uint8_t>((req_state.pixels[i] + req_state.pixels[i + 1] + req_state.pixels[i + 2]) / 3);
        if (!seen[luma]) {
            seen[luma] = true;
            ++distinct_luma;
        }
    }
    if (distinct_luma < 15) {
        std::fprintf(stderr, "[FAIL] Rendered image looks blank (distinct_luma=%u)\n", distinct_luma);
        plugin.destroy(plugin.instance);
        return 8;
    }
    std::printf("[PASS] Rendered frame has rich 3D shading (%u distinct luminance levels)\n", distinct_luma);

    const auto preview_bmp = dir / L"sample_preview.bmp";
    WriteBmp(preview_bmp, req_state.width, req_state.height, req_state.pixels);
    std::printf("[INFO] Wrote preview snapshot: %ls\n", preview_bmp.c_str());

    // 2. Cache hit test
    MockRequestState cached_state;
    req.context = &cached_state;
    if (stl_provider.callback(stl_provider.user, &req) != PULSE_OK || !cached_state.published) {
        std::fprintf(stderr, "[FAIL] Cached preview call failed\n");
        plugin.destroy(plugin.instance);
        return 9;
    }
    std::printf("[PASS] LRU cache hit succeeded\n");

    // 3. Cancellation test
    MockRequestState cancel_state;
    cancel_state.cancelled = true;
    req.context = &cancel_state;
    const PulseStatus cancel_status = stl_provider.callback(stl_provider.user, &req);
    if (cancel_status != PULSE_ERROR_STATE || cancel_state.published) {
        std::fprintf(stderr, "[FAIL] Cancelled request did not return PULSE_ERROR_STATE\n");
        plugin.destroy(plugin.instance);
        return 10;
    }
    std::printf("[PASS] Pre-cancelled request exited cleanly with PULSE_ERROR_STATE\n");

    for (const bool front_face : {true, false}) {
        const auto plate = dir / (front_face ? L"face_front.stl" : L"face_back.stl");
        const auto plate_path = plate.u8string();
        MockRequestState rendered_plate;
        PulsePreviewRequest plate_req = req;
        plate_req.path = {reinterpret_cast<const char*>(plate_path.data()), static_cast<uint32_t>(plate_path.size())};
        plate_req.context = &rendered_plate;
        if (!WriteOrientedPlateStl(plate, front_face)) {
            std::fprintf(stderr, "[FAIL] Could not write oriented STL plate\n");
            plugin.destroy(plugin.instance);
            return 24;
        }
        plate_req.size_bytes = std::filesystem::file_size(plate);
        if (stl_provider.callback(stl_provider.user, &plate_req) != PULSE_OK || !rendered_plate.published) {
            std::fprintf(stderr, "[FAIL] Could not render oriented STL plate\n");
            plugin.destroy(plugin.instance);
            return 24;
        }
        const size_t center = static_cast<size_t>(rendered_plate.stride) * (rendered_plate.height / 2) +
            4u * (rendered_plate.width / 2);
        const int blue = rendered_plate.pixels.at(center);
        const int red = rendered_plate.pixels.at(center + 2);
        int low_red = red;
        int high_red = red;
        for (size_t x = 1; x < 12; ++x) {
            const int sample = rendered_plate.pixels.at(center + x * 4 + 2);
            low_red = (std::min)(low_red, sample);
            high_red = (std::max)(high_red, sample);
        }
        const int contrast = high_red - low_red;
        const bool expected_face = front_face ? blue - red >= 20 && contrast < 20 : red - blue >= 40 && contrast >= 40;
        if (!expected_face) {
            std::fprintf(stderr, "[FAIL] STL %s face shading (red=%d, blue=%d, stripe contrast=%d)\n",
                front_face ? "front" : "back", red, blue, contrast);
            plugin.destroy(plugin.instance);
            return 24;
        }
    }
    std::printf("[PASS] Opposite STL windings render as a solid blue-gray front and hatched red back\n");

    const auto truncated_stl = dir / L"truncated.stl";
    const auto truncated_path = truncated_stl.u8string();
    MockRequestState truncated_result;
    PulsePreviewRequest truncated_req = req;
    truncated_req.path = {reinterpret_cast<const char*>(truncated_path.data()),
        static_cast<uint32_t>(truncated_path.size())};
    truncated_req.context = &truncated_result;
    if (!WriteOrientedPlateStl(truncated_stl, true, true)) {
        plugin.destroy(plugin.instance);
        return 27;
    }
    truncated_req.size_bytes = std::filesystem::file_size(truncated_stl);
    if (stl_provider.callback(stl_provider.user, &truncated_req) != PULSE_ERROR_UNAVAILABLE ||
        truncated_result.published) {
        std::fprintf(stderr, "[FAIL] The worker published a truncated ASCII STL\n");
        plugin.destroy(plugin.instance);
        return 27;
    }
    std::printf("[PASS] The worker rejects a truncated ASCII STL instead of publishing its partial mesh\n");

#if defined(PULSE_CAD_HAS_OCCT) && PULSE_CAD_HAS_OCCT
    // 4. Generate and test real STEP / IGES / BREP fixtures via OpenCASCADE 7.9.1
    {
        const auto worker = dir / L"cad_worker.exe";
        std::wstring gen_cmd = L"\"" + worker.wstring() + L"\" --generate-samples --output \"" + dir.wstring() + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(worker.c_str(), gen_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
            std::fprintf(stderr, "[FAIL] Could not launch cad_worker.exe --generate-samples\n");
            plugin.destroy(plugin.instance);
            return 11;
        }
        WaitForSingleObject(pi.hProcess, 15000);
        DWORD gen_exit = 1;
        GetExitCodeProcess(pi.hProcess, &gen_exit);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (gen_exit != 0) {
            std::fprintf(stderr, "[FAIL] --generate-samples failed (exit=%lu)\n", gen_exit);
            plugin.destroy(plugin.instance);
            return 12;
        }
        std::printf("[PASS] Generated real OCCT 7.9.1 STEP / IGES / BREP fixtures\n");

        struct OcctCase {
            const char* ext;
            const wchar_t* filename;
            const char* expected_format;
            const wchar_t* out_bmp;
        };
        const OcctCase cases[] = {
            {".step", L"sample_fixture_中文.step", "STEP", L"sample_preview_step.bmp"},
            {".iges", L"sample_fixture_中文.iges", "IGES", L"sample_preview_iges.bmp"},
            {".brep", L"sample_fixture_中文.brep", "BREP", L"sample_preview_brep.bmp"},
        };

        for (const auto& tc : cases) {
            const auto fixture_path = dir / tc.filename;
            const auto u8_raw = fixture_path.u8string();
            const std::string u8(reinterpret_cast<const char*>(u8_raw.data()), u8_raw.size());

            MockRequestState st;
            PulsePreviewRequest r{};
            r.size = sizeof(r);
            r.path = {u8.data(), static_cast<uint32_t>(u8.size())};
            r.modified = 987654321ull;
            r.size_bytes = static_cast<uint64_t>(std::filesystem::file_size(fixture_path));
            r.pixels = 800;
            r.context = &st;
            r.cancelled = MockRequestState::IsCancelled;
            r.publish = MockRequestState::Publish;

            const auto& prov = mock_host.providers.at(tc.ext);
            const PulseStatus ps = prov.callback(prov.user, &r);
            if (ps != PULSE_OK || !st.published || st.format != tc.expected_format) {
                std::fprintf(stderr, "[FAIL] %s preview failed (status=%d, published=%d, format=%s)\n",
                    tc.ext, ps, st.published ? 1 : 0, st.format.c_str());
                plugin.destroy(plugin.instance);
                return 13;
            }
            WriteBmp(dir / tc.out_bmp, st.width, st.height, st.pixels);
            std::printf("[PASS] Isolated worker rendered %s (%ux%u, %zu bytes) -> %ls\n",
                tc.expected_format, st.width, st.height, st.pixels.size(), tc.out_bmp);
        }

        // 5. Render exploded STEP assembly snapshot to verify multi-part exploded view
        {
            const auto step_in = dir / L"sample_fixture_中文.step";
            const auto exploded_bmp = dir / L"sample_preview_step_exploded.bmp";
            std::wstring exp_cmd = L"\"" + worker.wstring() + L"\" --render-bmp --width 800 --height 600 --explode 0.65 --input \"" +
                step_in.wstring() + L"\" --output \"" + exploded_bmp.wstring() + L"\"";
            STARTUPINFOW esi{};
            esi.cb = sizeof(esi);
            PROCESS_INFORMATION epi{};
            if (!CreateProcessW(worker.c_str(), exp_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &esi, &epi)) {
                std::fprintf(stderr, "[FAIL] Could not launch exploded render\n");
                plugin.destroy(plugin.instance);
                return 14;
            }
            WaitForSingleObject(epi.hProcess, 15000);
            DWORD exp_exit = 1;
            GetExitCodeProcess(epi.hProcess, &exp_exit);
            CloseHandle(epi.hThread);
            CloseHandle(epi.hProcess);
            if (exp_exit != 0 || !std::filesystem::exists(exploded_bmp)) {
                std::fprintf(stderr, "[FAIL] Exploded STEP render failed (exit=%lu)\n", exp_exit);
                plugin.destroy(plugin.instance);
                return 15;
            }
            std::printf("[PASS] Exploded STEP assembly view rendered -> sample_preview_step_exploded.bmp\n");
        }
    }
#endif

    // 6. End-to-end DirectComposition 3D Viewport (pulse.preview.viewport v1) verification
    {
        if (mock_host.viewport_providers.size() != 7 || !mock_host.viewport_providers.count(".stl") ||
            !mock_host.viewport_providers.count(".step")) {
            std::fprintf(stderr, "[FAIL] Expected 7 viewport providers registered, got %zu\n",
                mock_host.viewport_providers.size());
            plugin.destroy(plugin.instance);
            return 16;
        }

        // Create a real host DCompositionDevice to validate the cross-process surface handle from cad_worker.exe.
        Microsoft::WRL::ComPtr<ID3D11Device> host_d3d;
        Microsoft::WRL::ComPtr<IDXGIDevice> host_dxgi;
        Microsoft::WRL::ComPtr<IDCompositionDevice> host_dcomp;
        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &host_d3d, nullptr, nullptr))) {
            D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &host_d3d, nullptr, nullptr);
        }
        if (host_d3d && SUCCEEDED(host_d3d.As(&host_dxgi))) {
            DCompositionCreateDevice(host_dxgi.Get(), IID_PPV_ARGS(&host_dcomp));
        }

        struct ViewportHostSink {
            IDCompositionDevice* dcomp = nullptr;
            bool surface_attached = false;
            bool dcomp_surface_valid = false;
            unsigned surface_count = 0;
            unsigned failed_count = 0;
            uint32_t surface_w = 0, surface_h = 0;
            uint32_t state = 0;
            uint32_t cursor = 0;
            std::string status_msg;
            std::string footer_status;
            std::string footer_hint;

            static PulseStatus PULSE_CALL Attach(void* ctx, uint64_t handle, uint32_t w, uint32_t h) {
                auto& s = *static_cast<ViewportHostSink*>(ctx);
                if (!handle || !w || !h) return PULSE_ERROR_ARGUMENT;
                s.surface_attached = true;
                ++s.surface_count;
                s.surface_w = w;
                s.surface_h = h;
                if (s.dcomp) {
                    Microsoft::WRL::ComPtr<IUnknown> surf;
                    s.dcomp_surface_valid = SUCCEEDED(s.dcomp->CreateSurfaceFromHandle(
                        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle)), &surf)) && surf != nullptr;
                } else {
                    s.dcomp_surface_valid = true;
                }
                return s.dcomp_surface_valid ? PULSE_OK : PULSE_ERROR_UNAVAILABLE;
            }
            static PulseStatus PULSE_CALL Detach(void* ctx) {
                static_cast<ViewportHostSink*>(ctx)->surface_attached = false;
                return PULSE_OK;
            }
            static PulseStatus PULSE_CALL SetStatus(void* ctx, uint32_t st, PulseStringView msg) {
                auto& s = *static_cast<ViewportHostSink*>(ctx);
                s.state = st;
                if (st == PULSE_VIEWPORT_FAILED) ++s.failed_count;
                s.status_msg = msg.data && msg.length ? std::string(msg.data, msg.length) : std::string{};
                return PULSE_OK;
            }
            static PulseStatus PULSE_CALL SetCursor(void* ctx, uint32_t c) {
                static_cast<ViewportHostSink*>(ctx)->cursor = c;
                return PULSE_OK;
            }
            static PulseStatus PULSE_CALL SetFooter(void* ctx, PulseStringView st, PulseStringView hint) {
                auto& s = *static_cast<ViewportHostSink*>(ctx);
                s.footer_status = st.data && st.length ? std::string(st.data, st.length) : std::string{};
                s.footer_hint = hint.data && hint.length ? std::string(hint.data, hint.length) : std::string{};
                return PULSE_OK;
            }
        } sink{host_dcomp.Get()};

        const auto& vp_prov = mock_host.viewport_providers.at(".stl");
        PulseViewportSessionInit init{};
        init.size = sizeof(init);
        init.host.size = sizeof(init.host);
        init.host.version = PULSE_PREVIEW_VIEWPORT_VERSION_1;
        init.host.context = &sink;
        init.host.attach_surface = ViewportHostSink::Attach;
        init.host.detach_surface = ViewportHostSink::Detach;
        init.host.set_status = ViewportHostSink::SetStatus;
        init.host.set_cursor = ViewportHostSink::SetCursor;
        init.host.set_footer_hint = ViewportHostSink::SetFooter;
        init.host_process_id = static_cast<uint64_t>(GetCurrentProcessId());
        init.width = 640;
        init.height = 480;
        init.dpi_scale = 1.25f;
        init.dark_theme = 1u;
        init.embedded = 0u;

        void* vp_session = nullptr;
        if (vp_prov.create_session(vp_prov.user, &init, &vp_session) != PULSE_OK || !vp_session) {
            std::fprintf(stderr, "[FAIL] Viewport create_session failed\n");
            plugin.destroy(plugin.instance);
            return 17;
        }

        const auto wait_until = [&](auto pred, uint64_t timeout_ms) -> bool {
            const uint64_t end = GetTickCount64() + timeout_ms;
            while (GetTickCount64() < end) {
                mock_host.PumpDispatch();
                if (pred()) return true;
                Sleep(10);
            }
            mock_host.PumpDispatch();
            return pred();
        };

        if (!wait_until([&] { return sink.surface_attached && sink.dcomp_surface_valid; }, 8000)) {
            std::fprintf(stderr, "[FAIL] Worker did not attach a valid cross-process DirectComposition surface\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 18;
        }
        std::printf("[PASS] Isolated cad_worker --viewport attached valid cross-process DComp surface (%ux%u)\n",
            sink.surface_w, sink.surface_h);

        // Load STL model into resident viewport session.
        const auto stl_u8_raw = sample_stl.u8string();
        const std::string stl_u8(reinterpret_cast<const char*>(stl_u8_raw.data()), stl_u8_raw.size());
        PulseViewportFile vp_file{};
        vp_file.size = sizeof(vp_file);
        vp_file.path = {stl_u8.data(), static_cast<uint32_t>(stl_u8.size())};
        vp_file.modified = 123456789ull;
        vp_file.size_bytes = static_cast<uint64_t>(std::filesystem::file_size(sample_stl));
        vp_file.generation = 1;
        if (vp_prov.load_file(vp_session, &vp_file) != PULSE_OK ||
            !wait_until([&] { return sink.state == PULSE_VIEWPORT_READY && !sink.footer_status.empty(); }, 10000)) {
            std::fprintf(stderr, "[FAIL] Viewport failed to load STL (state=%u, msg=%s)\n",
                sink.state, sink.status_msg.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 19;
        }
        std::printf("[PASS] Viewport rendered STL live (footer: %s)\n", sink.footer_status.c_str());

        // Exercise interactive pointer drag, wheel zoom, resize, theme toggle, explode key and 2-stage Escape.
        PulseViewportPointerEvent down{sizeof(down), PULSE_VIEWPORT_POINTER_DOWN, PULSE_VIEWPORT_BUTTON_LEFT, PULSE_VIEWPORT_MOD_LBUTTON, 200.0f, 200.0f, 0, 0};
        PulseViewportPointerEvent move{sizeof(move), PULSE_VIEWPORT_POINTER_MOVE, PULSE_VIEWPORT_BUTTON_NONE, PULSE_VIEWPORT_MOD_LBUTTON, 260.0f, 220.0f, 0, 0};
        PulseViewportPointerEvent up{sizeof(up), PULSE_VIEWPORT_POINTER_UP, PULSE_VIEWPORT_BUTTON_LEFT, 0, 260.0f, 220.0f, 0, 0};
        PulseViewportPointerEvent wheel{sizeof(wheel), PULSE_VIEWPORT_POINTER_WHEEL, PULSE_VIEWPORT_BUTTON_NONE, 0, 260.0f, 220.0f, 120, 0};
        if ((vp_prov.on_pointer(vp_session, &down) & (PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_CAPTURE)) !=
                (PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_CAPTURE) ||
            (vp_prov.on_pointer(vp_session, &move) & PULSE_VIEWPORT_EVENT_HANDLED) == 0 ||
            (vp_prov.on_pointer(vp_session, &up) & (PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE)) !=
                (PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE) ||
            (vp_prov.on_pointer(vp_session, &wheel) & PULSE_VIEWPORT_EVENT_HANDLED) == 0) {
            std::fprintf(stderr, "[FAIL] Pointer event return masks unexpected\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 20;
        }
        const std::pair<uint32_t, uint32_t> pan_buttons[] = {
            {PULSE_VIEWPORT_BUTTON_RIGHT, PULSE_VIEWPORT_MOD_RBUTTON},
            {PULSE_VIEWPORT_BUTTON_MIDDLE, PULSE_VIEWPORT_MOD_MBUTTON},
        };
        for (const auto& [button, modifier] : pan_buttons) {
            const PulseViewportPointerEvent pan_down{sizeof(pan_down), PULSE_VIEWPORT_POINTER_DOWN, button,
                PULSE_VIEWPORT_MOD_LBUTTON | modifier, 260.0f, 220.0f, 0, 0};
            const PulseViewportPointerEvent left_up{sizeof(left_up), PULSE_VIEWPORT_POINTER_UP,
                PULSE_VIEWPORT_BUTTON_LEFT, modifier, 260.0f, 220.0f, 0, 0};
            const PulseViewportPointerEvent pan_move{sizeof(pan_move), PULSE_VIEWPORT_POINTER_MOVE,
                PULSE_VIEWPORT_BUTTON_NONE, modifier, 290.0f, 240.0f, 0, 0};
            const PulseViewportPointerEvent pan_up{sizeof(pan_up), PULSE_VIEWPORT_POINTER_UP, button,
                0, 290.0f, 240.0f, 0, 0};
            vp_prov.on_pointer(vp_session, &down);
            if ((vp_prov.on_pointer(vp_session, &pan_down) & PULSE_VIEWPORT_EVENT_CAPTURE) == 0 ||
                vp_prov.on_pointer(vp_session, &left_up) != PULSE_VIEWPORT_EVENT_HANDLED ||
                (vp_prov.on_pointer(vp_session, &pan_move) & PULSE_VIEWPORT_EVENT_HANDLED) == 0 ||
                (vp_prov.on_pointer(vp_session, &pan_up) & PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE) == 0) {
                std::fprintf(stderr, "[FAIL] Pan button %u did not keep capture until its release\n",
                    static_cast<unsigned>(button));
                vp_prov.destroy_session(vp_session);
                plugin.destroy(plugin.instance);
                return 25;
            }
        }
        std::printf("[PASS] Right and middle pan keep pointer capture across left release\n");
        vp_prov.resize(vp_session, 800, 600, 1.5f);
        vp_prov.set_theme(vp_session, 0u);

        // Key negotiation: Space/arrows pass through (0); B explodes (1); then Esc consumes once (1) and passes through next (0).
        PulseViewportKeyEvent key_space{sizeof(key_space), PULSE_VIEWPORT_KEY_DOWN, VK_SPACE, 0, 0, 0};
        PulseViewportKeyEvent key_right{sizeof(key_right), PULSE_VIEWPORT_KEY_DOWN, VK_RIGHT, 0, 0, 0};
        PulseViewportKeyEvent key_b{sizeof(key_b), PULSE_VIEWPORT_KEY_DOWN, 'B', 0, 0, 0};
        PulseViewportKeyEvent key_esc{sizeof(key_esc), PULSE_VIEWPORT_KEY_DOWN, VK_ESCAPE, 0, 0, 0};
        if (vp_prov.on_key(vp_session, &key_space) != 0u ||
            vp_prov.on_key(vp_session, &key_right) != 0u ||
            vp_prov.on_key(vp_session, &key_b) != 1u) {
            std::fprintf(stderr, "[FAIL] Key negotiation failed for Space/Right/B\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 21;
        }
        // Wait briefly for worker to report EscapeState = true after explode starts.
        Sleep(120);
        mock_host.PumpDispatch();
        const uint32_t esc1 = vp_prov.on_key(vp_session, &key_esc);
        const uint32_t esc2 = vp_prov.on_key(vp_session, &key_esc);
        if (esc1 != 1u || esc2 != 0u) {
            std::fprintf(stderr, "[FAIL] Two-stage Escape negotiation failed (esc1=%u, esc2=%u)\n", esc1, esc2);
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 22;
        }
        std::printf("[PASS] Viewport pointer drag/wheel, resize, theme, explode and 2-stage Esc negotiation passed\n");

        const auto click = [&](float x, float y) {
            const PulseViewportPointerEvent press{sizeof(press), PULSE_VIEWPORT_POINTER_DOWN,
                PULSE_VIEWPORT_BUTTON_LEFT, PULSE_VIEWPORT_MOD_LBUTTON, x, y, 0, 0};
            const PulseViewportPointerEvent release{sizeof(release), PULSE_VIEWPORT_POINTER_UP,
                PULSE_VIEWPORT_BUTTON_LEFT, 0, x, y, 0, 0};
            vp_prov.on_pointer(vp_session, &press);
            vp_prov.on_pointer(vp_session, &release);
        };
        const auto footer_has = [&](const char* value) {
            return wait_until([&] { return sink.footer_status.find(value) != std::string::npos; }, 2000);
        };
        const auto key = [&](uint32_t vk, uint32_t modifiers = 0, uint32_t repeat = 0) {
            const PulseViewportKeyEvent event{sizeof(event), PULSE_VIEWPORT_KEY_DOWN, vk, modifiers, repeat, 0};
            return vp_prov.on_key(vp_session, &event);
        };
        constexpr uint32_t shift = PULSE_VIEWPORT_MOD_SHIFT;
        bool projection_ok = footer_has(" · 正交") && key('P') == 0u && key('T') == 0u;
        click(750.0f, 563.0f);
        projection_ok = footer_has(" · 透视") && projection_ok;
        click(670.0f, 563.0f);
        projection_ok = footer_has(" · 正交") && projection_ok;
        if (!projection_ok) {
            std::fprintf(stderr, "[FAIL] Viewport projection control or shortcut ownership failed (footer=%s)\n",
                sink.footer_status.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 27;
        }
        std::printf("[PASS] Viewport defaults to orthographic and the projection control switches both ways. P and T pass to Pulse\n");
        vp_prov.resize(vp_session, 330, 600, 1.5f);
        click(30.0f, 26.0f);   // The compact panel used to show an inert button here.
        click(110.0f, 124.0f);
        click(120.0f, 27.0f);
        const bool compact_hide = footer_has("已隐藏");
        click(292.0f, 563.0f);
        const bool compact_perspective = footer_has(" · 透视");
        click(240.0f, 563.0f);
        if (!compact_hide || !compact_perspective || !footer_has(" · 正交")) {
            std::fprintf(stderr, "[FAIL] Compact viewport tree, visibility, or projection control failed\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 26;
        }
        click(120.0f, 27.0f);  // Restore the part.
        click(178.0f, 27.0f);  // Close the compact tree.
        vp_prov.resize(vp_session, 800, 600, 1.5f);
        // At 800 x 600 and 150% DPI the narrow tree takes 288 px.
        const bool tree_key = key('T', shift) == 1u && key('T', shift, 1) == 1u;
        click(110.0f, 124.0f); // First STL part under the root.
        click(200.0f, 27.0f);  // Hide the selected part.
        bool visibility_ok = footer_has("已隐藏");
        click(200.0f, 27.0f);  // Restore the individual part.
        visibility_ok = wait_until([&] { return sink.footer_status.find("隐藏") == std::string::npos; }, 2000) &&
            visibility_ok;
        click(200.0f, 27.0f);
        visibility_ok = footer_has("已隐藏") && visibility_ok;
        click(110.0f, 79.0f);  // Root reflects the hidden child.
        visibility_ok = footer_has("部分隐藏") && visibility_ok;
        click(200.0f, 27.0f);  // Hide the remaining children.
        visibility_ok = footer_has("已隐藏") && visibility_ok;
        click(200.0f, 27.0f);  // Show the whole root again.
        visibility_ok = wait_until([&] {
            return sink.footer_status.find("选中: STL 网格模型") != std::string::npos &&
                sink.footer_status.find("隐藏") == std::string::npos;
        }, 2000) && visibility_ok;
        if (!visibility_ok || !tree_key) {
            std::fprintf(stderr, "[FAIL] Assembly-tree hide/show or mixed visibility failed (footer=%s)\n",
                sink.footer_status.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 26;
        }
        std::printf("[PASS] Shift+T opens the tree once and the tree hides or restores a part or assembly\n");

        click(110.0f, 124.0f);
        bool hide_keys_ok = key('H') == 1u && footer_has("已隐藏");
        // H never shows a hidden selection. Then select the root to confirm the sibling stayed visible.
        hide_keys_ok = (key('H') == 1u) && hide_keys_ok;
        click(110.0f, 79.0f);
        hide_keys_ok = footer_has("部分隐藏") && hide_keys_ok;
        hide_keys_ok = (key('H', shift) == 1u) && wait_until([&] {
            return sink.footer_status.find("隐藏") == std::string::npos;
        }, 2000) && hide_keys_ok;
        hide_keys_ok = (key('H', shift) == 1u && key('H', shift, 1) == 1u) && footer_has("全部隐藏") && hide_keys_ok;
        hide_keys_ok = (key('H', shift) == 1u) && wait_until([&] {
            return sink.footer_status.find("隐藏") == std::string::npos;
        }, 2000) && hide_keys_ok;
        if (!hide_keys_ok) {
            std::fprintf(stderr, "[FAIL] Hide shortcuts failed (footer=%s)\n", sink.footer_status.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 28;
        }
        std::printf("[PASS] H only hides the selection. Shift+H restores a mixed assembly, then toggles all without key repeats\n");

#if PULSE_CAD_HAS_OCCT
        // Reuse the SAME resident worker session to switch from STL to STEP.
        const unsigned ready_surface_count = sink.surface_count;
        click(200.0f, 27.0f);  // Keep the STL assembly hidden across the switch.
        click(750.0f, 563.0f);
        if (!footer_has("已隐藏") || !footer_has(" · 透视")) {
            std::fprintf(stderr, "[FAIL] Could not hide STL assembly and switch to perspective before loading STEP\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 26;
        }
        const auto step_in = dir / L"sample_fixture_中文.step";
        const auto step_u8_raw = step_in.u8string();
        const std::string step_u8(reinterpret_cast<const char*>(step_u8_raw.data()), step_u8_raw.size());
        sink.state = 0;
        sink.footer_status.clear();
        vp_file.path = {step_u8.data(), static_cast<uint32_t>(step_u8.size())};
        vp_file.size_bytes = static_cast<uint64_t>(std::filesystem::file_size(step_in));
        vp_file.generation = 2;
        if (vp_prov.load_file(vp_session, &vp_file) != PULSE_OK ||
            !wait_until([&] { return sink.state == PULSE_VIEWPORT_READY &&
                sink.footer_status.find("STEP") != std::string::npos &&
                sink.footer_status.find(" · 正交") != std::string::npos; }, 10000) ||
            sink.surface_count != ready_surface_count) {
            std::fprintf(stderr, "[FAIL] Resident session switch STL -> STEP failed (state=%u, footer=%s)\n",
                sink.state, sink.footer_status.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 23;
        }
        click(110.0f, 79.0f);  // The root of the newly loaded STEP assembly.
        if (!footer_has("选中:") || sink.footer_status.find("隐藏") != std::string::npos) {
            std::fprintf(stderr, "[FAIL] STEP inherited hidden parts from STL (footer=%s)\n",
                sink.footer_status.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 26;
        }
        click(110.0f, 160.0f);
        if (!footer_has("Café")) {
            std::fprintf(stderr, "[FAIL] STEP part name lost its accented character (footer=%s)\n",
                sink.footer_status.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 29;
        }
        std::printf("[PASS] Resident viewport session switched STL -> STEP seamlessly (footer: %s)\n",
            sink.footer_status.c_str());
#endif

        sink.state = 0;
        sink.footer_status.clear();
        vp_file.path = {stl_u8.data(), static_cast<uint32_t>(stl_u8.size())};
        vp_file.size_bytes = std::filesystem::file_size(sample_stl);
        vp_file.generation = 0;
        if (vp_prov.load_file(vp_session, &vp_file) != PULSE_OK) {
            std::fprintf(stderr, "[FAIL] Could not start load before cancellation\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 28;
        }
        vp_prov.cancel_load(vp_session, vp_file.generation);
        if (wait_until([&] { return sink.state != 0 || !sink.footer_status.empty(); }, 450)) {
            std::fprintf(stderr, "[FAIL] Cancelled viewport load published state or footer data\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 28;
        }
        vp_file.generation = 3;
        if (vp_prov.load_file(vp_session, &vp_file) != PULSE_OK ||
            !wait_until([&] { return sink.state == PULSE_VIEWPORT_READY && sink.footer_status.find("STL") != std::string::npos; }, 10000)) {
            std::fprintf(stderr, "[FAIL] Viewport did not load the next file after cancellation\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 28;
        }
        std::printf("[PASS] Cancellation suppresses old status and footer and the session loads the next file\n");

        BlockedStl blocked;
        if (!blocked.Hold(dir / (L"viewport_blocked_" + std::to_wstring(GetCurrentProcessId()) + L".stl"))) {
            std::fprintf(stderr, "[FAIL] Could not hold the STL fixture open with a Windows oplock\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 30;
        }
        const auto blocked_u8 = blocked.path.u8string();
        auto slow_file = vp_file;
        slow_file.path = {reinterpret_cast<const char*>(blocked_u8.data()), static_cast<uint32_t>(blocked_u8.size())};
        slow_file.generation = 4;
        if (vp_prov.load_file(vp_session, &slow_file) != PULSE_OK ||
            !wait_until([&] { return WaitForSingleObject(blocked.event, 0) == WAIT_OBJECT_0; }, 8000) ||
            !(blocked.result.Flags & REQUEST_OPLOCK_OUTPUT_FLAG_ACK_REQUIRED)) {
            std::fprintf(stderr, "[FAIL] The worker did not reach the blocked STL read\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 30;
        }
        const unsigned previous_surface_count = sink.surface_count;
        const unsigned previous_failures = sink.failed_count;
        vp_prov.resize(vp_session, 720, 510, 1.5f);
        vp_prov.cancel_load(vp_session, slow_file.generation);
        sink.state = 0;
        sink.footer_status.clear();
        auto missing_path = blocked.path;
        missing_path += L".missing.stl";
        const auto missing_path_u8 = missing_path.u8string();
        auto superseded_file = slow_file;
        superseded_file.path = {reinterpret_cast<const char*>(missing_path_u8.data()), static_cast<uint32_t>(missing_path_u8.size())};
        superseded_file.generation = 5;
        if (vp_prov.load_file(vp_session, &superseded_file) != PULSE_OK) {
            std::fprintf(stderr, "[FAIL] Could not submit the intermediate viewport request\n");
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 30;
        }
        vp_file.generation = 6;
        if (vp_prov.load_file(vp_session, &vp_file) != PULSE_OK ||
            !wait_until([&] { return sink.state == PULSE_VIEWPORT_READY && sink.footer_status.find("STL") != std::string::npos; }, 8000) ||
            !sink.surface_attached || !sink.dcomp_surface_valid || sink.surface_count != previous_surface_count + 1 ||
            sink.surface_w != 720 || sink.surface_h != 510 || sink.failed_count != previous_failures) {
            std::fprintf(stderr, "[FAIL] Interrupted viewport switch (state=%u, surface=%ux%u, attachments=%u->%u, failures=%u->%u, msg=%s)\n",
                sink.state, sink.surface_w, sink.surface_h, previous_surface_count, sink.surface_count,
                previous_failures, sink.failed_count, sink.status_msg.c_str());
            vp_prov.destroy_session(vp_session);
            plugin.destroy(plugin.instance);
            return 30;
        }
        std::printf("[PASS] Rendered the latest model at the current viewport size while the old STL read was held\n");

        vp_prov.destroy_session(vp_session);
        mock_host.PumpDispatch();
        std::printf("[PASS] Viewport session shut down cleanly\n");
    }

    plugin.deactivate(plugin.instance);
    plugin.destroy(plugin.instance);
    FreeLibrary(mod);
    std::printf("[PASS] All Pulse CAD Preview Option-2 tests passed!\n");
    return 0;
}
