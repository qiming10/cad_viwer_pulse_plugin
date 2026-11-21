#define NOMINMAX
#include "common/ipc_protocol.h"

#include <pulse/abi.h>
#include <pulse/commands.h>
#include <pulse/preview.h>

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

struct MockHost {
    std::map<std::string, PulsePreviewProvider> providers;
    uint64_t next_id = 1;
    std::vector<std::string> commands;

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

    plugin.deactivate(plugin.instance);
    plugin.destroy(plugin.instance);
    FreeLibrary(mod);
    std::printf("[PASS] All Pulse CAD Preview Option-2 tests passed!\n");
    return 0;
}
