#define NOMINMAX
#include "common/cad_mesh.h"
#include "common/ipc_protocol.h"
#include "worker/loaders/occt_loader.h"
#include "worker/loaders/stl_loader.h"
#include "worker/renderer/d3d11_renderer.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace pulse_cad;

std::wstring LowerExtension(const std::filesystem::path& path) {
    std::wstring ext = path.extension().wstring();
    for (wchar_t& ch : ext) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return ext;
}

WorkerStatus LoadAnyCadFile(const std::filesystem::path& path, CadMesh& mesh, std::string& error) {
    const std::wstring ext = LowerExtension(path);
    if (ext == L".stl") {
        if (!LoadStlFile(path, mesh, error)) {
            return WorkerStatus::LoadFailed;
        }
        return mesh.Empty() ? WorkerStatus::EmptyGeometry : WorkerStatus::Ok;
    }
    if (ext == L".step" || ext == L".stp") {
        return LoadOcctFile(path, OcctFormat::Step, mesh, error);
    }
    if (ext == L".iges" || ext == L".igs") {
        return LoadOcctFile(path, OcctFormat::Iges, mesh, error);
    }
    if (ext == L".brep" || ext == L".brp") {
        return LoadOcctFile(path, OcctFormat::Brep, mesh, error);
    }
    error = "Unsupported CAD file extension.";
    return WorkerStatus::UnsupportedFormat;
}

void CopyTruncated(char* dst, size_t dst_size, const std::string& src) noexcept {
    if (!dst || dst_size == 0) return;
    const size_t n = (std::min)(dst_size - 1u, src.size());
    if (n > 0) {
        std::memcpy(dst, src.data(), n);
    }
    dst[n] = '\0';
}

bool WriteBgraBmp(const std::filesystem::path& out_path, uint32_t width, uint32_t height, const std::vector<uint8_t>& bgra) {
    const uint32_t stride = width * 4u;
    const uint32_t pixel_bytes = stride * height;
    if (bgra.size() < pixel_bytes) {
        return false;
    }

    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42; // "BM"
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + pixel_bytes;

    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(BITMAPINFOHEADER);
    ih.biWidth = static_cast<LONG>(width);
    ih.biHeight = -static_cast<LONG>(height); // Top-down BGRA
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = pixel_bytes;

    std::ofstream out(out_path, std::ios::binary);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    out.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(pixel_bytes));
    return static_cast<bool>(out);
}

int RunRenderShmMode(uint64_t shm_handle_val, uint32_t width, uint32_t height, const std::filesystem::path& input_path) {
    HANDLE shm = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shm_handle_val));
    if (!shm || shm == INVALID_HANDLE_VALUE) {
        return 2;
    }

    void* view = MapViewOfFile(shm, FILE_MAP_WRITE, 0, 0, kMaxShmBytes);
    if (!view) {
        return 3;
    }

    auto* header = static_cast<CadShmHeader*>(view);
    std::memset(header, 0, sizeof(CadShmHeader));
    header->magic = kShmMagic;
    header->version = kShmVersion;
    header->status = static_cast<uint32_t>(WorkerStatus::Pending);
    header->pixel_offset = kShmHeaderBytes;

    width = (std::clamp)(width, 64u, kMaxBitmapDim);
    height = (std::clamp)(height, 64u, kMaxBitmapDim);
    // Keep stride * height <= 16 MiB
    while (static_cast<uint64_t>(width) * height * 4ull > kMaxBitmapBytes) {
        width = (std::max)(64u, (width * 3u) / 4u);
        height = (std::max)(64u, (height * 3u) / 4u);
    }

    CadMesh mesh;
    std::string error;
    const WorkerStatus load_status = LoadAnyCadFile(input_path, mesh, error);
    if (load_status != WorkerStatus::Ok) {
        header->status = static_cast<uint32_t>(load_status);
        CopyTruncated(header->error_message, sizeof(header->error_message), error);
        UnmapViewOfFile(view);
        return 10;
    }

    std::vector<uint8_t> bgra;
    if (!RenderOffscreenBgra(mesh, width, height, bgra, error)) {
        header->status = static_cast<uint32_t>(WorkerStatus::RenderFailed);
        CopyTruncated(header->error_message, sizeof(header->error_message), error);
        UnmapViewOfFile(view);
        return 11;
    }

    const uint32_t stride = width * 4u;
    const uint32_t byte_count = stride * height;
    if (byte_count > kMaxBitmapBytes || bgra.size() != byte_count) {
        header->status = static_cast<uint32_t>(WorkerStatus::BufferTooSmall);
        CopyTruncated(header->error_message, sizeof(header->error_message), "Rendered bitmap exceeds 16 MiB Pulse limit.");
        UnmapViewOfFile(view);
        return 12;
    }

    uint8_t* dst_pixels = static_cast<uint8_t*>(view) + kShmHeaderBytes;
    std::memcpy(dst_pixels, bgra.data(), byte_count);

    header->width = width;
    header->height = height;
    header->stride = stride;
    header->byte_count = byte_count;
    header->triangle_count = mesh.TriangleCount();
    header->edge_count = mesh.EdgeSegmentCount();
    header->face_count = mesh.face_count;
    header->solid_count = mesh.solid_count;
    header->bbox_min[0] = mesh.bounds.min_pt.x;
    header->bbox_min[1] = mesh.bounds.min_pt.y;
    header->bbox_min[2] = mesh.bounds.min_pt.z;
    header->bbox_max[0] = mesh.bounds.max_pt.x;
    header->bbox_max[1] = mesh.bounds.max_pt.y;
    header->bbox_max[2] = mesh.bounds.max_pt.z;
    CopyTruncated(header->format, sizeof(header->format), mesh.format);
    header->status = static_cast<uint32_t>(WorkerStatus::Ok);

    UnmapViewOfFile(view);
    return 0;
}

int RunRenderBmpMode(const std::filesystem::path& input_path, const std::filesystem::path& output_path, uint32_t width, uint32_t height, float explode_factor) {
    CadMesh mesh;
    std::string error;
    if (LoadAnyCadFile(input_path, mesh, error) != WorkerStatus::Ok) {
        return 10;
    }
    std::vector<uint8_t> bgra;
    if (!RenderOffscreenBgra(mesh, width, height, bgra, error, explode_factor)) {
        return 11;
    }
    return WriteBgraBmp(output_path, width, height, bgra) ? 0 : 12;
}

int RunDumpTreeMode(const std::filesystem::path& input_path, const std::filesystem::path& output_path) {
    CadMesh mesh;
    std::string error;
    if (LoadAnyCadFile(input_path, mesh, error) != WorkerStatus::Ok) {
        return 10;
    }
    std::ofstream out(output_path, std::ios::binary);
    if (!out) return 12;
    for (size_t i = 0; i < mesh.tree_nodes.size(); ++i) {
        const auto& n = mesh.tree_nodes[i];
        int depth = 0;
        int32_t p = n.parent_index;
        while (p >= 0 && static_cast<size_t>(p) < mesh.tree_nodes.size() && depth < 32) {
            ++depth;
            p = mesh.tree_nodes[p].parent_index;
        }
        for (int d = 0; d < depth; ++d) out << "  ";
        out << "- " << n.name;
        if (n.part_index >= 0) out << " [part=" << n.part_index << "]";
        out << "\n";
    }
    return 0;
}

int RunViewerMode(const std::filesystem::path& input_path) {
    CadMesh mesh;
    std::string error;
    if (LoadAnyCadFile(input_path, mesh, error) != WorkerStatus::Ok) {
        std::wstring msg(error.begin(), error.end());
        MessageBoxW(nullptr, msg.c_str(), L"Pulse CAD 3D Viewer", MB_OK | MB_ICONERROR);
        return 10;
    }
    const std::wstring title = L"Pulse CAD 3D - " + input_path.filename().wstring() +
        L"  [左键:旋转/选中 | 右键:平移 | 滚轮:缩放 | XY/XZ/YZ/1-6:视图 | B:爆炸 | Shift+T:树 | H:隐藏选中 | Shift+H:隐藏/显示全部 | W:线框 | R:复位]";
    if (!RunInteractiveViewer(mesh, title, error)) {
        std::wstring msg(error.begin(), error.end());
        MessageBoxW(nullptr, msg.c_str(), L"Pulse CAD 3D Viewer", MB_OK | MB_ICONERROR);
        return 11;
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Enable crisp Per-Monitor V2 DPI scaling for HiDPI displays (prevents blurry toolbar/text).
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Suppress Windows Error Reporting popups if a malformed CAD file triggers a crash inside this isolated worker.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 2) {
        if (argv) LocalFree(argv);
        return 1;
    }

    std::wstring mode;
    std::filesystem::path input_path;
    std::filesystem::path output_path;
    uint64_t shm_handle = 0;
    uint64_t pipe_in_handle = 0;
    uint64_t pipe_out_handle = 0;
    uint32_t width = 1024;
    uint32_t height = 768;
    float dpi_scale = 1.0f;
    bool dark_theme = false;
    float explode_factor = 0.0f;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--render" || arg == L"--render-bmp" || arg == L"--viewer" ||
            arg == L"--viewport" || arg == L"--generate-samples" || arg == L"--dump-tree") {
            mode = arg;
        } else if (arg == L"--input" && i + 1 < argc) {
            input_path = argv[++i];
        } else if (arg == L"--output" && i + 1 < argc) {
            output_path = argv[++i];
        } else if (arg == L"--shm" && i + 1 < argc) {
            shm_handle = std::wcstoull(argv[++i], nullptr, 10);
        } else if (arg == L"--pipe-in" && i + 1 < argc) {
            pipe_in_handle = std::wcstoull(argv[++i], nullptr, 10);
        } else if (arg == L"--pipe-out" && i + 1 < argc) {
            pipe_out_handle = std::wcstoull(argv[++i], nullptr, 10);
        } else if (arg == L"--width" && i + 1 < argc) {
            width = static_cast<uint32_t>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--height" && i + 1 < argc) {
            height = static_cast<uint32_t>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--dpi" && i + 1 < argc) {
            dpi_scale = std::wcstof(argv[++i], nullptr);
        } else if (arg == L"--dark" && i + 1 < argc) {
            dark_theme = std::wcstoul(argv[++i], nullptr, 10) != 0;
        } else if (arg == L"--explode" && i + 1 < argc) {
            explode_factor = std::wcstof(argv[++i], nullptr);
        }
    }
    LocalFree(argv);

    if (mode == L"--viewport") {
        return RunDirectCompositionViewport(
            pipe_in_handle, pipe_out_handle, width, height, dpi_scale, dark_theme, LoadAnyCadFile);
    }
    if (mode == L"--generate-samples" && !output_path.empty()) {
        std::string err;
        return GenerateOcctTestFixtures(output_path, err) ? 0 : 20;
    }
    if (input_path.empty()) {
        return 2;
    }
    if (mode == L"--render") {
        return RunRenderShmMode(shm_handle, width, height, input_path);
    }
    if (mode == L"--render-bmp" && !output_path.empty()) {
        return RunRenderBmpMode(input_path, output_path, width, height, explode_factor);
    }
    if (mode == L"--dump-tree" && !output_path.empty()) {
        return RunDumpTreeMode(input_path, output_path);
    }
    if (mode == L"--viewer") {
        return RunViewerMode(input_path);
    }
    return 1;
}
