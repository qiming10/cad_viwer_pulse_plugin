#pragma once

#include <cstddef>
#include <cstdint>

namespace pulse_cad {

inline constexpr uint32_t kShmMagic = 0x50434144u; // "PCAD"
inline constexpr uint32_t kShmVersion = 1u;

// Pulse preview bitmap hard limit is 16 MiB (16 * 1024 * 1024 bytes).
inline constexpr uint32_t kMaxBitmapBytes = 16u * 1024u * 1024u;
inline constexpr uint32_t kMaxBitmapDim = 4096u;
inline constexpr uint32_t kShmHeaderBytes = 4096u;
inline constexpr uint32_t kMaxShmBytes = kShmHeaderBytes + kMaxBitmapBytes;

enum class WorkerStatus : uint32_t {
    Pending = 0,
    Ok = 1,
    InvalidArgs = 2,
    UnsupportedFormat = 3,
    OcctDisabled = 4,
    LoadFailed = 5,
    EmptyGeometry = 6,
    RenderFailed = 7,
    BufferTooSmall = 8,
};

#pragma pack(push, 8)
struct CadShmHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t status;         // WorkerStatus
    uint32_t width;          // 1..4096
    uint32_t height;         // 1..4096
    uint32_t stride;         // width * 4
    uint32_t byte_count;     // stride * height <= 16 MiB
    uint32_t pixel_offset;   // Byte offset from start of SHM (kShmHeaderBytes)
    uint32_t triangle_count;
    uint32_t edge_count;
    uint32_t face_count;
    uint32_t solid_count;
    float bbox_min[3];
    float bbox_max[3];
    char format[32];         // Null-terminated ASCII: "STEP", "STL", "IGES", "BREP"
    char error_message[256]; // Null-terminated UTF-8 diagnostic on failure
};
#pragma pack(pop)

static_assert(sizeof(CadShmHeader) <= kShmHeaderBytes, "CadShmHeader exceeds reserved header page");

inline bool ValidatePremultipliedBgra(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t stride) noexcept {
    if (!pixels || width == 0 || height == 0 || width > kMaxBitmapDim || height > kMaxBitmapDim) {
        return false;
    }
    if (stride < width * 4u) {
        return false;
    }
    const uint64_t total = static_cast<uint64_t>(stride) * height;
    if (total == 0 || total > kMaxBitmapBytes) {
        return false;
    }
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < width; ++x) {
            const uint8_t* px = row + static_cast<size_t>(x) * 4u;
            if (px[0] > px[3] || px[1] > px[3] || px[2] > px[3]) {
                return false;
            }
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// DirectComposition Interactive Viewport Pipe Protocol (--viewport mode)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kVpPipeMagic = 0x50565032u; // "PVP2"
inline constexpr uint32_t kVpMaxPayloadBytes = 256u * 1024u;

enum class VpMsgKind : uint32_t {
    LoadFile = 1,
    CancelLoad = 2,
    Resize = 3,
    SetTheme = 4,
    SetVisible = 5,
    Pointer = 6,
    Key = 7,
    Shutdown = 8,
};

enum class VpEvtKind : uint32_t {
    SurfaceAttached = 101,
    Status = 102,
    Cursor = 103,
    Footer = 104,
    EscapeState = 105,
};

#pragma pack(push, 8)
struct VpPipeHeader {
    uint32_t magic;
    uint32_t kind;
    uint32_t payload_bytes;
    uint32_t reserved;
};

struct VpLoadFileHeader {
    uint64_t generation;
    uint32_t path_utf8_bytes;
    uint32_t reserved;
};

struct VpCancelLoadPayload {
    uint64_t generation;
};

struct VpResizePayload {
    uint32_t width;
    uint32_t height;
    float dpi_scale;
    uint32_t reserved;
};

struct VpBoolPayload {
    uint32_t value;
    uint32_t reserved;
};

struct VpPointerPayload {
    uint32_t kind;
    uint32_t button;
    uint32_t modifiers;
    float x;
    float y;
    int32_t wheel_delta;
};

struct VpKeyPayload {
    uint32_t kind;
    uint32_t vk;
    uint32_t modifiers;
    uint32_t repeat;
};

struct VpSurfacePayload {
    uint64_t worker_surface_handle;
    uint32_t width;
    uint32_t height;
};

struct VpStatusHeader {
    uint64_t generation;
    uint32_t state;
    uint32_t message_bytes;
    uint32_t for_load;
    uint32_t reserved;
};

struct VpCursorPayload {
    uint32_t cursor_kind;
    uint32_t reserved;
};

struct VpFooterHeader {
    uint64_t generation;
    uint32_t status_bytes;
    uint32_t hint_bytes;
};

struct VpEscapeStatePayload {
    uint64_t generation;
    uint32_t value;
    uint32_t reserved;
};
#pragma pack(pop)

} // namespace pulse_cad
