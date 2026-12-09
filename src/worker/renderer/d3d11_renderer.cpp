#define NOMINMAX
#include "worker/renderer/d3d11_renderer.h"
#include "worker/renderer/assembly_visibility.h"
#include <pulse/preview_viewport.h>

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <DirectXMath.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace pulse_cad {
namespace {

using DirectX::XMFLOAT3;
using DirectX::XMFLOAT4;
using DirectX::XMFLOAT4X4;
using DirectX::XMMATRIX;
using DirectX::XMVECTOR;
using Microsoft::WRL::ComPtr;

constexpr UINT_PTR kAnimTimerId = 1;
constexpr UINT_PTR kCamTimerId = 2;

enum ControlId : int {
    kBtnTree = 100,
    kBtnReset = 101,
    kBtnIso = 102,
    kBtnFront = 103,
    kBtnTop = 104,
    kBtnRight = 105,
    kBtnWire = 106,
    kBtnEdges = 107,
    kBtnExplode = 108,
    kSliderExplode = 109,
    kLabelExplode = 110,
    kTreeView = 111,
    kTreeHeader = 112,
    kBtnVisibility = 113,
    kBtnProjection = 114,
};

// Modern Fluent palette
constexpr COLORREF kColToolbarBg      = RGB(246, 248, 252);
constexpr COLORREF kColBorder         = RGB(214, 222, 234);
constexpr COLORREF kColBtnBg          = RGB(255, 255, 255);
constexpr COLORREF kColBtnHoverBg     = RGB(234, 242, 255);
constexpr COLORREF kColBtnHoverBorder = RGB(59, 130, 246);
constexpr COLORREF kColBtnPressBg     = RGB(219, 234, 254);
constexpr COLORREF kColBtnActiveBg    = RGB(37, 99, 235);
constexpr COLORREF kColBtnActiveHover = RGB(29, 78, 216);
constexpr COLORREF kColTextPrimary    = RGB(26, 34, 48);
constexpr COLORREF kColTextMuted      = RGB(94, 108, 128);
constexpr COLORREF kColSidebarBg      = RGB(250, 251, 254);

std::wstring Utf8ToWideStr(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

constexpr const char* kBackgroundShaderSrc = R"(
cbuffer SceneCB : register(b0) {
    float4x4 mvp;
    float4x4 world;
    float4 cameraPos;
    float4 lightKeyDir;
    float4 lightFillDir;
    float4 highlightParams; // w > 0.5 => dark studio theme
    float4 overrideColor;
};

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.9999, 1.0);
    return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
    bool dark = highlightParams.w > 0.5;
    float3 topColor = dark ? float3(0.145, 0.160, 0.190) : float3(0.94, 0.96, 0.985);
    float3 botColor = dark ? float3(0.090, 0.100, 0.125) : float3(0.83, 0.87, 0.925);
    float3 bg = lerp(topColor, botColor, saturate(i.uv.y));
    float2 d = i.uv - float2(0.5, 0.45);
    float vignette = saturate(1.0 - dot(d, d) * 0.36);
    bg *= lerp(0.93, 1.01, vignette);
    return float4(bg, 1.0);
}
)";

constexpr const char* kMeshShaderSrc = R"(
cbuffer SceneCB : register(b0) {
    float4x4 mvp;
    float4x4 world;
    float4 cameraPos;
    float4 lightKeyDir;
    float4 lightFillDir;
    float4 highlightParams; // x: >0.5 selected, < -0.1 dimmed
    float4 overrideColor;
};

struct VSIn {
    float3 pos : POSITION;
    float3 norm : NORMAL;
    float4 color : COLOR;
};

struct VSOut {
    float4 pos : SV_POSITION;
    float3 worldPos : TEXCOORD0;
    float3 worldNorm : TEXCOORD1;
    float4 color : COLOR;
};

VSOut VSMain(VSIn v) {
    VSOut o;
    float4 wp = mul(float4(v.pos, 1.0), world);
    o.pos = mul(float4(v.pos, 1.0), mvp);
    o.worldPos = wp.xyz;
    o.worldNorm = mul(float4(v.norm, 0.0), world).xyz;
    o.color = v.color;
    return o;
}

float4 PSMain(VSOut i, bool isFrontFace : SV_IsFrontFace) : SV_TARGET {
    float3 n = normalize(i.worldNorm);
    if (!isFrontFace) n = -n;
    float3 v = normalize(cameraPos.xyz - i.worldPos);

    float3 keyL = normalize(lightKeyDir.xyz);
    float3 fillL = normalize(lightFillDir.xyz);

    float ndlKey = saturate(dot(n, keyL));
    float ndlFill = saturate(dot(n, fillL));
    float hemi = 0.5 + 0.5 * n.z;

    float3 hKey = normalize(keyL + v);
    float spec = pow(saturate(dot(n, hKey)), 36.0) * 0.28;
    float rim = pow(1.0 - saturate(dot(n, v)), 2.8) * 0.16;

    float3 ambient = lerp(float3(0.25, 0.28, 0.32), float3(0.44, 0.48, 0.54), hemi);
    float3 diffuse = float3(0.76, 0.77, 0.79) * ndlKey + float3(0.30, 0.34, 0.40) * ndlFill;
    float3 base = isFrontFace ? i.color.rgb : float3(0.85, 0.24, 0.29);

    if (highlightParams.x > 0.5) {
        // Warm CAD selection highlight (amber-orange)
        float3 selTint = float3(1.0, 0.60, 0.18);
        base = isFrontFace ? lerp(base, selTint, 0.68) : base * 1.15;
        rim *= 2.4;
        spec *= 1.35;
    } else if (highlightParams.x < -0.1) {
        // Subtle context dim on unselected parts when a selection is active
        float gray = dot(base, float3(0.299, 0.587, 0.114));
        base = lerp(base, float3(gray, gray, gray), 0.32) * 0.88;
    }

    float3 lit = saturate(base * (ambient + diffuse) + float3(spec + rim, spec + rim * 0.95, spec + rim * 0.85));
    if (!isFrontFace) {
        // The hatch still separates the sides when the model's own color is red.
        float stripe = abs(frac((i.pos.x + i.pos.y) / 12.0) - 0.5);
        lit *= lerp(0.68, 1.0, smoothstep(0.035, 0.15, stripe));
    }
    return float4(lit, 1.0);
}

float4 PSPick(VSOut i) : SV_TARGET {
    return overrideColor;
}
)";

constexpr const char* kEdgeShaderSrc = R"(
cbuffer SceneCB : register(b0) {
    float4x4 mvp;
    float4x4 world;
    float4 cameraPos;
    float4 lightKeyDir;
    float4 lightFillDir;
    float4 highlightParams;
    float4 overrideColor;
};

struct VSIn {
    float3 pos : POSITION;
    float4 color : COLOR;
};

struct VSOut {
    float4 pos : SV_POSITION;
    float4 color : COLOR;
};

VSOut VSMain(VSIn v) {
    VSOut o;
    o.pos = mul(float4(v.pos, 1.0), mvp);
    o.pos.z -= 0.000018 * o.pos.w;
    o.color = v.color;
    return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
    if (overrideColor.a > 0.01) {
        return overrideColor;
    }
    return i.color;
}
)";

constexpr const char* kCubeShaderSrc = R"(
cbuffer CubeCB : register(b0) {
    float4x4 mvp;
    float4 tint;
};

Texture2D faceTex : register(t0);
SamplerState faceSampler : register(s0);

struct VSIn {
    float3 pos : POSITION;
    float3 norm : NORMAL;
    float2 uv : TEXCOORD0;
};

struct VSOut {
    float4 pos : SV_POSITION;
    float3 norm : TEXCOORD0;
    float2 uv : TEXCOORD1;
};

VSOut VSMain(VSIn v) {
    VSOut o;
    o.pos = mul(float4(v.pos, 1.0), mvp);
    o.norm = v.norm;
    o.uv = v.uv;
    return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
    float4 tex = faceTex.Sample(faceSampler, i.uv);
    float3 n = normalize(i.norm);
    float shade = 0.86 + 0.14 * saturate(n.z * 0.65 + n.x * 0.25 - n.y * 0.25 + 0.35);
    float3 col = tex.rgb * shade;
    col = lerp(col, tint.rgb, tint.a);
    return float4(saturate(col), 1.0);
}
)";

struct CubeVertex {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
};

struct alignas(16) CubeConstants {
    XMFLOAT4X4 mvp;
    XMFLOAT4 tint;
};

struct NavCubeResources {
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Buffer> vb;       // 6 faces * 6 vertices = 36
    ComPtr<ID3D11Buffer> triad_vb; // 3 axis lines = 6 EdgeVertex
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11ShaderResourceView> face_srvs[6];
    bool ready = false;
};

struct alignas(16) SceneConstants {
    XMFLOAT4X4 mvp;
    XMFLOAT4X4 world;
    XMFLOAT4 camera_pos;
    XMFLOAT4 light_key_dir;
    XMFLOAT4 light_fill_dir;
    XMFLOAT4 highlight_params;
    XMFLOAT4 override_color;
};

struct CameraFrame {
    XMMATRIX view_proj;
    XMFLOAT4 camera_pos;
    XMFLOAT4 light_key_dir;
    XMFLOAT4 light_fill_dir;
};

struct OrbitCamera {
    float yaw = 0.68f;
    float pitch = 0.46f;
    float distance = 3.0f;
    XMFLOAT3 target{0.0f, 0.0f, 0.0f};

    void FitBounds(const BoundingBox& bounds, float explode_factor = 0.0f) noexcept {
        const Vec3 c = bounds.Center();
        const float r = bounds.Radius() * (1.0f + explode_factor * 0.9f);
        target = {c.x, c.y, c.z};
        yaw = 0.68f;
        pitch = 0.46f;
        distance = (std::max)(r / 0.30f, 1e-3f);
    }

    void Pan(float dx, float dy, uint32_t viewport_height) noexcept {
        using namespace DirectX;
        const float cp = std::cos(pitch);
        const XMVECTOR view_dir = XMVectorSet(cp * std::cos(yaw), cp * std::sin(yaw), std::sin(pitch), 0.0f);
        const XMVECTOR up = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
        const XMVECTOR right_dir = XMVector3Normalize(XMVector3Cross(up, view_dir));
        const XMVECTOR cam_up = XMVector3Cross(view_dir, right_dir);
        const float world_h = 2.0f * distance * std::tan(XMConvertToRadians(38.0f) * 0.5f);
        const float scale = world_h / (std::max)(1.0f, static_cast<float>(viewport_height));
        XMVECTOR tgt = XMVectorAdd(XMLoadFloat3(&target), XMVectorScale(right_dir, -dx * scale));
        tgt = XMVectorAdd(tgt, XMVectorScale(cam_up, dy * scale));
        XMStoreFloat3(&target, tgt);
    }

    CameraFrame BuildFrame(float aspect, float model_radius, float explode_factor, bool ortho = false) const noexcept {
        using namespace DirectX;
        const float cp = std::cos(pitch);
        const float sp = std::sin(pitch);
        const float cy = std::cos(yaw);
        const float sy = std::sin(yaw);

        const XMVECTOR tgt = XMLoadFloat3(&target);
        const XMVECTOR offset = XMVectorSet(distance * cp * cy, distance * cp * sy, distance * sp, 0.0f);
        const XMVECTOR eye = XMVectorAdd(tgt, offset);
        const XMVECTOR up = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);

        const float effective_radius = model_radius * (1.0f + explode_factor * 1.4f);
        const float safe_aspect = (std::max)(aspect, 0.1f);
        const float fov_y = XMConvertToRadians(38.0f);
        const float near_plane = ortho
            ? (std::max)(0.001f, distance - effective_radius * 4.0f)
            : (std::max)(distance - effective_radius * 2.0f, distance * 0.12f);
        const float far_plane = distance + effective_radius * 4.0f + 1.0f;

        const XMMATRIX view = XMMatrixLookAtRH(eye, tgt, up);
        const XMMATRIX proj = ortho
            ? XMMatrixOrthographicRH(2.0f * distance * std::tan(fov_y * 0.5f) * safe_aspect,
                                     2.0f * distance * std::tan(fov_y * 0.5f), near_plane, far_plane)
            : XMMatrixPerspectiveFovRH(fov_y, safe_aspect, near_plane, far_plane);

        const XMVECTOR view_dir = XMVector3Normalize(XMVectorSubtract(eye, tgt));
        const XMVECTOR right_dir = XMVector3Normalize(XMVector3Cross(up, view_dir));
        const XMVECTOR cam_up = XMVector3Normalize(XMVector3Cross(view_dir, right_dir));
        const XMVECTOR key_dir = XMVector3Normalize(
            XMVectorAdd(XMVectorAdd(XMVectorScale(view_dir, 0.55f), XMVectorScale(right_dir, 0.45f)),
                        XMVectorScale(cam_up, 0.80f)));
        const XMVECTOR fill_dir = XMVector3Normalize(
            XMVectorAdd(XMVectorAdd(XMVectorScale(view_dir, 0.35f), XMVectorScale(right_dir, -0.75f)),
                        XMVectorScale(cam_up, 0.25f)));

        CameraFrame frame{};
        frame.view_proj = view * proj;
        XMStoreFloat4(&frame.camera_pos, eye);
        XMStoreFloat4(&frame.light_key_dir, key_dir);
        XMStoreFloat4(&frame.light_fill_dir, fill_dir);
        return frame;
    }
};

struct CameraDrag {
    uint32_t button = 0;
    bool pan = false;

    bool Begin(uint32_t pressed, uint32_t left_button, bool shift) noexcept {
        // A pan button can take over a left drag and owns it until release.
        if (button != 0 && (pressed == left_button || button != left_button)) return false;
        button = pressed;
        pan = pressed != left_button || shift;
        return true;
    }
};

struct D3DResources {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;

    ComPtr<ID3D11VertexShader> bg_vs;
    ComPtr<ID3D11PixelShader> bg_ps;

    ComPtr<ID3D11VertexShader> mesh_vs;
    ComPtr<ID3D11PixelShader> mesh_ps;
    ComPtr<ID3D11PixelShader> pick_ps;
    ComPtr<ID3D11InputLayout> mesh_layout;

    ComPtr<ID3D11VertexShader> edge_vs;
    ComPtr<ID3D11PixelShader> edge_ps;
    ComPtr<ID3D11InputLayout> edge_layout;

    ComPtr<ID3D11Buffer> scene_cb;
    ComPtr<ID3D11Buffer> mesh_vb;
    ComPtr<ID3D11Buffer> mesh_ib;
    ComPtr<ID3D11Buffer> edge_vb;

    ComPtr<ID3D11RasterizerState> rs_solid;
    ComPtr<ID3D11RasterizerState> rs_wire;
    ComPtr<ID3D11RasterizerState> rs_lines_msaa;
    ComPtr<ID3D11BlendState> blend_alpha;
    ComPtr<ID3D11DepthStencilState> ds_enabled;
    ComPtr<ID3D11DepthStencilState> ds_disabled;

    std::vector<CadPart> parts;
    std::vector<CadTreeNode> tree_nodes;
    uint32_t total_indices = 0;
    uint32_t total_edge_vertices = 0;
};

bool CompileShader(const char* src, const char* entry, const char* target, ComPtr<ID3DBlob>& blob, std::string& error) {
    ComPtr<ID3DBlob> err_blob;
    const HRESULT hr = D3DCompile(
        src, std::strlen(src), nullptr, nullptr, nullptr,
        entry, target, D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        &blob, &err_blob);
    if (FAILED(hr)) {
        if (err_blob && err_blob->GetBufferPointer()) {
            error.assign(static_cast<const char*>(err_blob->GetBufferPointer()), err_blob->GetBufferSize());
        } else {
            error = "D3DCompile failed.";
        }
        return false;
    }
    return true;
}

bool CreateDevice(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& ctx, std::string& error) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        D3D_FEATURE_LEVEL created_level{};
        const HRESULT hr = D3D11CreateDevice(
            nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &device, &created_level, &ctx);
        if (SUCCEEDED(hr)) return true;
    }
    error = "Failed to create D3D11 device (both Hardware and WARP failed).";
    return false;
}

void QueryBestMsaa(ID3D11Device* device, DXGI_FORMAT fmt, UINT& out_count, UINT& out_quality) noexcept {
    for (UINT count : {8u, 4u, 2u}) {
        UINT q = 0;
        if (SUCCEEDED(device->CheckMultisampleQualityLevels(fmt, count, &q)) && q > 0) {
            out_count = count;
            out_quality = q - 1;
            return;
        }
    }
    out_count = 1;
    out_quality = 0;
}

bool InitPipelineStates(D3DResources& r, std::string& error) {
    ComPtr<ID3DBlob> vs_blob, ps_blob, pick_blob;

    if (!CompileShader(kBackgroundShaderSrc, "VSMain", "vs_4_0", vs_blob, error) ||
        !CompileShader(kBackgroundShaderSrc, "PSMain", "ps_4_0", ps_blob, error)) {
        return false;
    }
    if (FAILED(r.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &r.bg_vs)) ||
        FAILED(r.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &r.bg_ps))) {
        error = "Failed to create background shaders.";
        return false;
    }

    vs_blob.Reset();
    ps_blob.Reset();
    if (!CompileShader(kMeshShaderSrc, "VSMain", "vs_4_0", vs_blob, error) ||
        !CompileShader(kMeshShaderSrc, "PSMain", "ps_4_0", ps_blob, error) ||
        !CompileShader(kMeshShaderSrc, "PSPick", "ps_4_0", pick_blob, error)) {
        return false;
    }
    if (FAILED(r.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &r.mesh_vs)) ||
        FAILED(r.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &r.mesh_ps)) ||
        FAILED(r.device->CreatePixelShader(pick_blob->GetBufferPointer(), pick_blob->GetBufferSize(), nullptr, &r.pick_ps))) {
        error = "Failed to create mesh/pick shaders.";
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC mesh_elems[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(CadVertex, px), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(CadVertex, nx), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(CadVertex, r), D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(r.device->CreateInputLayout(
            mesh_elems, static_cast<UINT>(std::size(mesh_elems)),
            vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &r.mesh_layout))) {
        error = "Failed to create mesh input layout.";
        return false;
    }

    vs_blob.Reset();
    ps_blob.Reset();
    if (!CompileShader(kEdgeShaderSrc, "VSMain", "vs_4_0", vs_blob, error) ||
        !CompileShader(kEdgeShaderSrc, "PSMain", "ps_4_0", ps_blob, error)) {
        return false;
    }
    if (FAILED(r.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &r.edge_vs)) ||
        FAILED(r.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &r.edge_ps))) {
        error = "Failed to create edge shaders.";
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC edge_elems[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(EdgeVertex, px), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(EdgeVertex, r), D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(r.device->CreateInputLayout(
            edge_elems, static_cast<UINT>(std::size(edge_elems)),
            vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &r.edge_layout))) {
        error = "Failed to create edge input layout.";
        return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(SceneConstants);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(r.device->CreateBuffer(&cb_desc, nullptr, &r.scene_cb))) {
        error = "Failed to create scene constant buffer.";
        return false;
    }

    D3D11_RASTERIZER_DESC rs_desc{};
    rs_desc.FillMode = D3D11_FILL_SOLID;
    rs_desc.CullMode = D3D11_CULL_NONE;
    rs_desc.FrontCounterClockwise = TRUE;
    rs_desc.DepthClipEnable = TRUE;
    rs_desc.MultisampleEnable = TRUE;
    rs_desc.AntialiasedLineEnable = TRUE;
    rs_desc.SlopeScaledDepthBias = 1.2f;
    rs_desc.DepthBias = 2;
    if (FAILED(r.device->CreateRasterizerState(&rs_desc, &r.rs_solid))) {
        error = "Failed to create solid rasterizer state.";
        return false;
    }

    rs_desc.SlopeScaledDepthBias = 0.0f;
    rs_desc.DepthBias = 0;
    if (FAILED(r.device->CreateRasterizerState(&rs_desc, &r.rs_lines_msaa))) {
        error = "Failed to create line rasterizer state.";
        return false;
    }

    rs_desc.FillMode = D3D11_FILL_WIREFRAME;
    if (FAILED(r.device->CreateRasterizerState(&rs_desc, &r.rs_wire))) {
        error = "Failed to create wireframe rasterizer state.";
        return false;
    }

    D3D11_BLEND_DESC blend_desc{};
    blend_desc.RenderTarget[0].BlendEnable = TRUE;
    blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(r.device->CreateBlendState(&blend_desc, &r.blend_alpha))) {
        error = "Failed to create alpha blend state.";
        return false;
    }

    D3D11_DEPTH_STENCIL_DESC ds_desc{};
    ds_desc.DepthEnable = TRUE;
    ds_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds_desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    if (FAILED(r.device->CreateDepthStencilState(&ds_desc, &r.ds_enabled))) {
        error = "Failed to create depth stencil state.";
        return false;
    }

    ds_desc.DepthEnable = FALSE;
    ds_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (FAILED(r.device->CreateDepthStencilState(&ds_desc, &r.ds_disabled))) {
        error = "Failed to create disabled depth stencil state.";
        return false;
    }

    return true;
}

bool UploadMeshGeometry(D3DResources& r, const CadMesh& mesh, std::string& error) {
    r.mesh_vb.Reset();
    r.mesh_ib.Reset();
    r.edge_vb.Reset();
    r.total_indices = 0;
    r.total_edge_vertices = 0;
    r.parts.clear();
    r.tree_nodes.clear();

    if (mesh.vertices.empty() || mesh.indices.empty()) {
        error = "Empty CAD geometry.";
        return false;
    }

    D3D11_BUFFER_DESC vb_desc{};
    vb_desc.ByteWidth = static_cast<UINT>(mesh.vertices.size() * sizeof(CadVertex));
    vb_desc.Usage = D3D11_USAGE_IMMUTABLE;
    vb_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vb_data{mesh.vertices.data(), 0, 0};
    if (FAILED(r.device->CreateBuffer(&vb_desc, &vb_data, &r.mesh_vb))) {
        error = "Failed to create mesh vertex buffer.";
        return false;
    }

    D3D11_BUFFER_DESC ib_desc{};
    ib_desc.ByteWidth = static_cast<UINT>(mesh.indices.size() * sizeof(uint32_t));
    ib_desc.Usage = D3D11_USAGE_IMMUTABLE;
    ib_desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA ib_data{mesh.indices.data(), 0, 0};
    if (FAILED(r.device->CreateBuffer(&ib_desc, &ib_data, &r.mesh_ib))) {
        error = "Failed to create mesh index buffer.";
        return false;
    }
    r.total_indices = static_cast<uint32_t>(mesh.indices.size());

    if (!mesh.edge_vertices.empty()) {
        D3D11_BUFFER_DESC evb_desc{};
        evb_desc.ByteWidth = static_cast<UINT>(mesh.edge_vertices.size() * sizeof(EdgeVertex));
        evb_desc.Usage = D3D11_USAGE_IMMUTABLE;
        evb_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA evb_data{mesh.edge_vertices.data(), 0, 0};
        if (SUCCEEDED(r.device->CreateBuffer(&evb_desc, &evb_data, &r.edge_vb))) {
            r.total_edge_vertices = static_cast<uint32_t>(mesh.edge_vertices.size());
        }
    }

    r.parts = mesh.parts;
    r.tree_nodes = mesh.tree_nodes;
    if (r.parts.empty()) {
        CadPart whole{};
        whole.name = "Part 1";
        whole.index_start = 0;
        whole.index_count = r.total_indices;
        whole.edge_start = 0;
        whole.edge_count = r.total_edge_vertices;
        whole.bounds = mesh.bounds;
        r.parts.push_back(std::move(whole));
    }
    return true;
}

bool InitPipelineAndGeometry(D3DResources& r, const CadMesh& mesh, std::string& error) {
    return InitPipelineStates(r, error) && UploadMeshGeometry(r, mesh, error);
}

XMMATRIX ComputePartWorld(const CadPart& part, bool exploded, float explode_scale) noexcept {
    if (!exploded) {
        return DirectX::XMMatrixIdentity();
    }
    const float d = explode_scale * part.explode_weight;
    return DirectX::XMMatrixTranslation(part.explode_dir.x * d, part.explode_dir.y * d, part.explode_dir.z * d);
}

void UploadPartConstants(
    D3DResources& r,
    const CameraFrame& frame,
    const XMMATRIX& world,
    float highlight_mode,
    const XMFLOAT4& override_col) {
    using namespace DirectX;
    SceneConstants cb{};
    XMStoreFloat4x4(&cb.mvp, XMMatrixTranspose(world * frame.view_proj));
    XMStoreFloat4x4(&cb.world, XMMatrixTranspose(world));
    cb.camera_pos = frame.camera_pos;
    cb.light_key_dir = frame.light_key_dir;
    cb.light_fill_dir = frame.light_fill_dir;
    cb.highlight_params = {highlight_mode, 0.0f, 0.0f, 0.0f};
    cb.override_color = override_col;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(r.ctx->Map(r.scene_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        r.ctx->Unmap(r.scene_cb.Get(), 0);
    }
}

void DrawFrame(
    D3DResources& r,
    ID3D11RenderTargetView* rtv,
    ID3D11DepthStencilView* dsv,
    uint32_t width,
    uint32_t height,
    const OrbitCamera& camera,
    float model_radius,
    bool wireframe,
    bool show_edges,
    float explode_factor,
    const std::vector<uint8_t>* selected_parts,
    bool dark_theme = false,
    bool ortho = false,
    uint32_t viewport_x = 0,
    std::span<const uint8_t> hidden_parts = {}) {
    using namespace DirectX;
    const float clear_color[4] = {
        dark_theme ? 0.11f : 0.88f,
        dark_theme ? 0.12f : 0.91f,
        dark_theme ? 0.15f : 0.95f,
        1.0f
    };
    r.ctx->ClearRenderTargetView(rtv, clear_color);
    r.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);

    D3D11_VIEWPORT bg_vp{};
    bg_vp.Width = static_cast<float>(width);
    bg_vp.Height = static_cast<float>(height);
    bg_vp.MinDepth = 0.0f;
    bg_vp.MaxDepth = 1.0f;
    r.ctx->RSSetViewports(1, &bg_vp);
    r.ctx->OMSetRenderTargets(1, &rtv, dsv);

    // 1. Studio gradient background
    D3D11_MAPPED_SUBRESOURCE bg_mapped{};
    if (SUCCEEDED(r.ctx->Map(r.scene_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &bg_mapped))) {
        SceneConstants sc{};
        sc.highlight_params = XMFLOAT4(0.0f, 0.0f, 0.0f, dark_theme ? 1.0f : 0.0f);
        std::memcpy(bg_mapped.pData, &sc, sizeof(sc));
        r.ctx->Unmap(r.scene_cb.Get(), 0);
    }
    ID3D11Buffer* bg_cb[] = {r.scene_cb.Get()};
    r.ctx->PSSetConstantBuffers(0, 1, bg_cb);
    r.ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    r.ctx->OMSetDepthStencilState(r.ds_disabled.Get(), 0);
    r.ctx->RSSetState(r.rs_solid.Get());
    r.ctx->IASetInputLayout(nullptr);
    r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.ctx->VSSetShader(r.bg_vs.Get(), nullptr, 0);
    r.ctx->PSSetShader(r.bg_ps.Get(), nullptr, 0);
    r.ctx->Draw(3, 0);

    const uint32_t vp_left = (std::min)(viewport_x, width > 16u ? width - 16u : 0u);
    const uint32_t scene_w = (std::max)(1u, width - vp_left);
    D3D11_VIEWPORT vp{};
    vp.TopLeftX = static_cast<float>(vp_left);
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(scene_w);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    r.ctx->RSSetViewports(1, &vp);

    const float clamped_explode = (std::clamp)(explode_factor, 0.0f, 1.0f);
    const CameraFrame frame = camera.BuildFrame(
        static_cast<float>(scene_w) / static_cast<float>((std::max)(1u, height)),
        model_radius, clamped_explode, ortho);
    ID3D11Buffer* cbs[] = {r.scene_cb.Get()};
    r.ctx->VSSetConstantBuffers(0, 1, cbs);
    r.ctx->PSSetConstantBuffers(0, 1, cbs);
    r.ctx->OMSetDepthStencilState(r.ds_enabled.Get(), 0);

    bool any_selected = false;
    if (selected_parts && selected_parts->size() == r.parts.size()) {
        for (size_t i = 0; i < selected_parts->size(); ++i) {
            if ((*selected_parts)[i] && (hidden_parts.empty() || !hidden_parts[i])) {
                any_selected = true;
                break;
            }
        }
    }

    const bool exploded = clamped_explode > 1e-4f && r.parts.size() > 1u;
    const bool per_part = exploded || any_selected || !hidden_parts.empty();
    const float explode_scale = clamped_explode * model_radius * 1.15f;

    // 2. Shaded CAD geometry
    r.ctx->RSSetState(wireframe ? r.rs_wire.Get() : r.rs_solid.Get());
    r.ctx->IASetInputLayout(r.mesh_layout.Get());
    const UINT stride = sizeof(CadVertex);
    const UINT offset = 0;
    ID3D11Buffer* vb = r.mesh_vb.Get();
    r.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    r.ctx->IASetIndexBuffer(r.mesh_ib.Get(), DXGI_FORMAT_R32_UINT, 0);
    r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.ctx->VSSetShader(r.mesh_vs.Get(), nullptr, 0);
    r.ctx->PSSetShader(r.mesh_ps.Get(), nullptr, 0);

    if (!per_part) {
        UploadPartConstants(r, frame, XMMatrixIdentity(), 0.0f, {0, 0, 0, 0});
        r.ctx->DrawIndexed(r.total_indices, 0, 0);
    } else {
        for (size_t i = 0; i < r.parts.size(); ++i) {
            const auto& part = r.parts[i];
            if (part.index_count == 0 || (!hidden_parts.empty() && hidden_parts[i])) continue;
            const bool is_sel = any_selected && (*selected_parts)[i] != 0;
            const float hl = is_sel ? 1.0f : (any_selected ? -0.3f : 0.0f);
            UploadPartConstants(r, frame, ComputePartWorld(part, exploded, explode_scale), hl, {0, 0, 0, 0});
            r.ctx->DrawIndexed(part.index_count, part.index_start, 0);
        }
    }

    // 3. Anti-aliased alpha-blended topological CAD edge overlay
    if (!wireframe && show_edges && r.edge_vb && r.total_edge_vertices >= 2u) {
        const float blend_factor[4] = {0, 0, 0, 0};
        r.ctx->OMSetBlendState(r.blend_alpha.Get(), blend_factor, 0xFFFFFFFFu);
        r.ctx->RSSetState(r.rs_lines_msaa.Get());
        r.ctx->IASetInputLayout(r.edge_layout.Get());
        const UINT edge_stride = sizeof(EdgeVertex);
        const UINT edge_offset = 0;
        ID3D11Buffer* evb = r.edge_vb.Get();
        r.ctx->IASetVertexBuffers(0, 1, &evb, &edge_stride, &edge_offset);
        r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        r.ctx->VSSetShader(r.edge_vs.Get(), nullptr, 0);
        r.ctx->PSSetShader(r.edge_ps.Get(), nullptr, 0);

        if (!per_part) {
            UploadPartConstants(r, frame, XMMatrixIdentity(), 0.0f, {0.14f, 0.18f, 0.24f, 0.74f});
            r.ctx->Draw(r.total_edge_vertices, 0);
        } else {
            for (size_t i = 0; i < r.parts.size(); ++i) {
                const auto& part = r.parts[i];
                if (part.edge_count < 2u || (!hidden_parts.empty() && hidden_parts[i])) continue;
                const bool is_sel = any_selected && (*selected_parts)[i] != 0;
                const XMFLOAT4 edge_col = is_sel
                    ? XMFLOAT4{0.92f, 0.34f, 0.04f, 0.98f}
                    : (any_selected ? XMFLOAT4{0.18f, 0.22f, 0.28f, 0.42f} : XMFLOAT4{0.14f, 0.18f, 0.24f, 0.74f});
                UploadPartConstants(r, frame, ComputePartWorld(part, exploded, explode_scale), 0.0f, edge_col);
                r.ctx->Draw(part.edge_count, part.edge_start);
            }
        }
        r.ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    }
}

bool CreateCubeFaceTexture(
    ID3D11Device* device,
    const wchar_t* title,
    const wchar_t* subtitle,
    COLORREF accent_col,
    ComPtr<ID3D11ShaderResourceView>& out_srv) {
    constexpr int kTexSize = 256;
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kTexSize;
    bmi.bmiHeader.biHeight = -kTexSize; // Top-down BGRA
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HDC mem_dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!mem_dc || !bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        if (mem_dc) DeleteDC(mem_dc);
        return false;
    }

    HGDIOBJ old_bmp = SelectObject(mem_dc, bmp);
    RECT full{0, 0, kTexSize, kTexSize};
    HBRUSH bg_br = CreateSolidBrush(RGB(246, 249, 253));
    FillRect(mem_dc, &full, bg_br);
    DeleteObject(bg_br);

    // Subtle crisp inner frame border
    HPEN border_pen = CreatePen(PS_SOLID, 6, RGB(166, 180, 198));
    HBRUSH card_br = CreateSolidBrush(RGB(252, 253, 255));
    HGDIOBJ old_pen = SelectObject(mem_dc, border_pen);
    HGDIOBJ old_br = SelectObject(mem_dc, card_br);
    RoundRect(mem_dc, 6, 6, kTexSize - 6, kTexSize - 6, 22, 22);
    SelectObject(mem_dc, old_pen);
    SelectObject(mem_dc, old_br);
    DeleteObject(border_pen);
    DeleteObject(card_br);

    // Subtle top accent strip
    RECT accent_rc{28, 16, kTexSize - 28, 24};
    HBRUSH acc_br = CreateSolidBrush(accent_col);
    FillRect(mem_dc, &accent_rc, acc_br);
    DeleteObject(acc_br);

    SetBkMode(mem_dc, TRANSPARENT);
    HFONT title_font = CreateFontW(-94, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    HFONT sub_font = CreateFontW(-44, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    HGDIOBJ old_font = SelectObject(mem_dc, title_font);
    SetTextColor(mem_dc, RGB(26, 36, 52));
    RECT r_title{0, 38, kTexSize, 164};
    DrawTextW(mem_dc, title, -1, &r_title, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(mem_dc, sub_font);
    SetTextColor(mem_dc, accent_col);
    RECT r_sub{0, 164, kTexSize, 228};
    DrawTextW(mem_dc, subtitle, -1, &r_sub, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    SelectObject(mem_dc, old_font);
    DeleteObject(title_font);
    DeleteObject(sub_font);
    GdiFlush();

    // Force opaque alpha channel
    auto* px = static_cast<uint8_t*>(bits);
    for (int i = 0; i < kTexSize * kTexSize; ++i) {
        px[i * 4 + 3] = 255u;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kTexSize;
    td.Height = kTexSize;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{bits, kTexSize * 4u, 0};

    ComPtr<ID3D11Texture2D> tex;
    const bool ok = SUCCEEDED(device->CreateTexture2D(&td, &init, &tex)) &&
                    SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &out_srv));

    SelectObject(mem_dc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem_dc);
    return ok;
}

bool InitNavCube(ID3D11Device* device, NavCubeResources& cube) {
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    std::string err;
    if (!CompileShader(kCubeShaderSrc, "VSMain", "vs_4_0", vs_blob, err) ||
        !CompileShader(kCubeShaderSrc, "PSMain", "ps_4_0", ps_blob, err)) {
        return false;
    }
    if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &cube.vs)) ||
        FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &cube.ps))) {
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC elems[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(CubeVertex, px), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(CubeVertex, nx), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, offsetof(CubeVertex, u),  D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(device->CreateInputLayout(elems, static_cast<UINT>(std::size(elems)),
            vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &cube.layout))) {
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(CubeConstants);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &cube.cb))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(device->CreateSamplerState(&sd, &cube.sampler))) return false;

    // 6 faces: 0:+Z(上 XY), 1:-Z(下 -XY), 2:-Y(前 XZ), 3:+Y(后 -XZ), 4:+X(右 YZ), 5:-X(左 -YZ)
    struct FaceSpec { const wchar_t* title; const wchar_t* sub; COLORREF col; };
    const FaceSpec specs[6] = {
        {L"上", L"XY",  RGB(37, 99, 235)},
        {L"下", L"-XY", RGB(37, 99, 235)},
        {L"前", L"XZ",  RGB(22, 163, 74)},
        {L"后", L"-XZ", RGB(22, 163, 74)},
        {L"右", L"YZ",  RGB(220, 38, 38)},
        {L"左", L"-YZ", RGB(220, 38, 38)},
    };
    for (int i = 0; i < 6; ++i) {
        if (!CreateCubeFaceTexture(device, specs[i].title, specs[i].sub, specs[i].col, cube.face_srvs[i])) {
            return false;
        }
    }

    std::vector<CubeVertex> verts;
    verts.reserve(36);
    auto push_face = [&](XMFLOAT3 tl, XMFLOAT3 tr, XMFLOAT3 br, XMFLOAT3 bl, XMFLOAT3 n) {
        verts.push_back({tl.x, tl.y, tl.z, n.x, n.y, n.z, 0.0f, 0.0f});
        verts.push_back({tr.x, tr.y, tr.z, n.x, n.y, n.z, 1.0f, 0.0f});
        verts.push_back({br.x, br.y, br.z, n.x, n.y, n.z, 1.0f, 1.0f});
        verts.push_back({tl.x, tl.y, tl.z, n.x, n.y, n.z, 0.0f, 0.0f});
        verts.push_back({br.x, br.y, br.z, n.x, n.y, n.z, 1.0f, 1.0f});
        verts.push_back({bl.x, bl.y, bl.z, n.x, n.y, n.z, 0.0f, 1.0f});
    };
    // 0: +Z (Top / XY)
    push_face({-1,  1,  1}, { 1,  1,  1}, { 1, -1,  1}, {-1, -1,  1}, {0, 0,  1});
    // 1: -Z (Bottom / -XY)
    push_face({-1, -1, -1}, { 1, -1, -1}, { 1,  1, -1}, {-1,  1, -1}, {0, 0, -1});
    // 2: -Y (Front / XZ)
    push_face({-1, -1,  1}, { 1, -1,  1}, { 1, -1, -1}, {-1, -1, -1}, {0, -1, 0});
    // 3: +Y (Back / -XZ)
    push_face({ 1,  1,  1}, {-1,  1,  1}, {-1,  1, -1}, { 1,  1, -1}, {0,  1, 0});
    // 4: +X (Right / YZ)
    push_face({ 1, -1,  1}, { 1,  1,  1}, { 1,  1, -1}, { 1, -1, -1}, { 1, 0, 0});
    // 5: -X (Left / -YZ)
    push_face({-1,  1,  1}, {-1, -1,  1}, {-1, -1, -1}, {-1,  1, -1}, {-1, 0, 0});

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = static_cast<UINT>(verts.size() * sizeof(CubeVertex));
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vinit{verts.data(), 0, 0};
    if (FAILED(device->CreateBuffer(&vbd, &vinit, &cube.vb))) return false;

    // RGB XYZ Axis triad anchored cleanly at (-1.18, -1.18, -1.18)
    constexpr float o = -1.18f;
    constexpr float L = 1.45f;
    const EdgeVertex triad[6] = {
        {o, o, o, 0.90f, 0.22f, 0.22f, 1.0f}, {o + L, o, o, 0.90f, 0.22f, 0.22f, 1.0f}, // +X Red
        {o, o, o, 0.14f, 0.72f, 0.34f, 1.0f}, {o, o + L, o, 0.14f, 0.72f, 0.34f, 1.0f}, // +Y Green
        {o, o, o, 0.18f, 0.45f, 0.95f, 1.0f}, {o, o, o + L, 0.18f, 0.45f, 0.95f, 1.0f}, // +Z Blue
    };
    D3D11_BUFFER_DESC tbd{};
    tbd.ByteWidth = sizeof(triad);
    tbd.Usage = D3D11_USAGE_IMMUTABLE;
    tbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA tinit{triad, 0, 0};
    device->CreateBuffer(&tbd, &tinit, &cube.triad_vb);

    cube.ready = true;
    return true;
}

XMMATRIX BuildNavCubeViewProj(const OrbitCamera& camera) noexcept {
    using namespace DirectX;
    const float cp = std::cos(camera.pitch);
    const float sp = std::sin(camera.pitch);
    const float cy = std::cos(camera.yaw);
    const float sy = std::sin(camera.yaw);
    constexpr float kCubeCamDist = 5.4f;
    const XMVECTOR eye = XMVectorSet(kCubeCamDist * cp * cy, kCubeCamDist * cp * sy, kCubeCamDist * sp, 0.0f);
    const XMVECTOR tgt = XMVectorZero();
    const XMVECTOR up = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
    const XMMATRIX view = XMMatrixLookAtRH(eye, tgt, up);
    const XMMATRIX proj = XMMatrixPerspectiveFovRH(XMConvertToRadians(35.0f), 1.0f, 0.5f, 20.0f);
    return view * proj;
}

void DrawNavCube(
    D3DResources& r,
    NavCubeResources& cube,
    ID3D11RenderTargetView* rtv,
    ID3D11DepthStencilView* dsv,
    int cube_x,
    int cube_y,
    int cube_size,
    const OrbitCamera& camera,
    int hovered_face) {
    if (!cube.ready || cube_size < 32) return;
    using namespace DirectX;

    // Clear depth only (safe because main CAD model is already drawn) so cube renders cleanly on top.
    r.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = static_cast<float>(cube_x);
    vp.TopLeftY = static_cast<float>(cube_y);
    vp.Width = static_cast<float>(cube_size);
    vp.Height = static_cast<float>(cube_size);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    r.ctx->RSSetViewports(1, &vp);
    r.ctx->OMSetRenderTargets(1, &rtv, dsv);
    r.ctx->OMSetDepthStencilState(r.ds_enabled.Get(), 0);
    r.ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    r.ctx->RSSetState(r.rs_lines_msaa.Get());

    const XMMATRIX mvp = BuildNavCubeViewProj(camera);
    const UINT stride = sizeof(CubeVertex);
    const UINT offset = 0;
    ID3D11Buffer* vb = cube.vb.Get();
    r.ctx->IASetInputLayout(cube.layout.Get());
    r.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.ctx->VSSetShader(cube.vs.Get(), nullptr, 0);
    r.ctx->PSSetShader(cube.ps.Get(), nullptr, 0);
    ID3D11Buffer* cb = cube.cb.Get();
    r.ctx->VSSetConstantBuffers(0, 1, &cb);
    r.ctx->PSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* smp = cube.sampler.Get();
    r.ctx->PSSetSamplers(0, 1, &smp);

    for (int f = 0; f < 6; ++f) {
        CubeConstants cc{};
        XMStoreFloat4x4(&cc.mvp, XMMatrixTranspose(mvp));
        cc.tint = (f == hovered_face) ? XMFLOAT4{0.23f, 0.51f, 0.96f, 0.34f} : XMFLOAT4{0, 0, 0, 0};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(r.ctx->Map(cube.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, &cc, sizeof(cc));
            r.ctx->Unmap(cube.cb.Get(), 0);
        }
        ID3D11ShaderResourceView* srv = cube.face_srvs[f].Get();
        r.ctx->PSSetShaderResources(0, 1, &srv);
        r.ctx->Draw(6, static_cast<UINT>(f * 6));
    }

    // Draw RGB XYZ axis triad beside cube corner
    if (cube.triad_vb) {
        CameraFrame dummy{};
        dummy.view_proj = mvp;
        UploadPartConstants(r, dummy, XMMatrixIdentity(), 0.0f, {0, 0, 0, 0});
        ID3D11Buffer* scb = r.scene_cb.Get();
        r.ctx->VSSetConstantBuffers(0, 1, &scb);
        r.ctx->PSSetConstantBuffers(0, 1, &scb);
        r.ctx->IASetInputLayout(r.edge_layout.Get());
        const UINT es = sizeof(EdgeVertex);
        const UINT eo = 0;
        ID3D11Buffer* tvb = cube.triad_vb.Get();
        r.ctx->IASetVertexBuffers(0, 1, &tvb, &es, &eo);
        r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        r.ctx->VSSetShader(r.edge_vs.Get(), nullptr, 0);
        r.ctx->PSSetShader(r.edge_ps.Get(), nullptr, 0);
        r.ctx->Draw(6, 0);
    }
}

struct NavCubeHit {
    bool hit = false;
    int face = -1; // 0..5
    float target_yaw = 0.68f;
    float target_pitch = 0.46f;
};

NavCubeHit HitTestNavCube(int mx, int my, int cube_x, int cube_y, int cube_size, const OrbitCamera& camera) noexcept {
    NavCubeHit result{};
    if (cube_size < 32 || mx < cube_x || my < cube_y || mx >= cube_x + cube_size || my >= cube_y + cube_size) {
        return result;
    }
    using namespace DirectX;
    const float ndc_x = (2.0f * static_cast<float>(mx - cube_x) / static_cast<float>(cube_size)) - 1.0f;
    const float ndc_y = 1.0f - (2.0f * static_cast<float>(my - cube_y) / static_cast<float>(cube_size));

    const XMMATRIX inv_vp = XMMatrixInverse(nullptr, BuildNavCubeViewProj(camera));
    const XMVECTOR p_near = XMVector3TransformCoord(XMVectorSet(ndc_x, ndc_y, 0.0f, 1.0f), inv_vp);
    const XMVECTOR p_far  = XMVector3TransformCoord(XMVectorSet(ndc_x, ndc_y, 1.0f, 1.0f), inv_vp);
    const XMVECTOR ray_dir_v = XMVector3Normalize(XMVectorSubtract(p_far, p_near));

    XMFLOAT3 ro{}, rd{};
    XMStoreFloat3(&ro, p_near);
    XMStoreFloat3(&rd, ray_dir_v);

    // Ray-AABB slab intersection against [-1, 1]^3
    float tmin = -1e9f, tmax = 1e9f;
    const float o[3]{ro.x, ro.y, ro.z};
    const float d[3]{rd.x, rd.y, rd.z};
    for (int a = 0; a < 3; ++a) {
        if (std::fabs(d[a]) < 1e-6f) {
            if (o[a] < -1.0f || o[a] > 1.0f) return result;
        } else {
            float t1 = (-1.0f - o[a]) / d[a];
            float t2 = ( 1.0f - o[a]) / d[a];
            if (t1 > t2) std::swap(t1, t2);
            tmin = (std::max)(tmin, t1);
            tmax = (std::min)(tmax, t2);
            if (tmin > tmax) return result;
        }
    }
    if (tmax < 0.0f) return result;
    const float t = (tmin >= 0.0f) ? tmin : tmax;
    const float hx = ro.x + rd.x * t;
    const float hy = ro.y + rd.y * t;
    const float hz = ro.z + rd.z * t;

    result.hit = true;
    const float ax = std::fabs(hx), ay = std::fabs(hy), az = std::fabs(hz);

    // Identify dominant face for hover highlighting
    if (az >= ax && az >= ay) {
        result.face = (hz >= 0.0f) ? 0 : 1;
    } else if (ay >= ax && ay >= az) {
        result.face = (hy < 0.0f) ? 2 : 3;
    } else {
        result.face = (hx >= 0.0f) ? 4 : 5;
    }

    // Corner click -> isometric corner; Edge click -> 45-deg edge view; Face click -> exact orthogonal view
    const float sx = (ax > 0.68f) ? (hx >= 0.0f ? 1.0f : -1.0f) : 0.0f;
    const float sy = (ay > 0.68f) ? (hy >= 0.0f ? 1.0f : -1.0f) : 0.0f;
    const float sz = (az > 0.68f) ? (hz >= 0.0f ? 1.0f : -1.0f) : 0.0f;
    const int active_axes = (sx != 0.0f ? 1 : 0) + (sy != 0.0f ? 1 : 0) + (sz != 0.0f ? 1 : 0);

    constexpr float kPi = 3.14159265f;
    if (active_axes >= 2) {
        const float horiz = std::sqrt(sx * sx + sy * sy);
        if (horiz > 0.01f) {
            result.target_yaw = std::atan2(sy, sx);
            result.target_pitch = std::atan2(sz, horiz);
            result.target_pitch = (std::clamp)(result.target_pitch, -1.54f, 1.54f);
            return result;
        }
    }

    switch (result.face) {
        case 0: result.target_yaw = -kPi * 0.5f; result.target_pitch =  1.54f; break; // +Z Top (XY)
        case 1: result.target_yaw = -kPi * 0.5f; result.target_pitch = -1.54f; break; // -Z Bottom (-XY)
        case 2: result.target_yaw = -kPi * 0.5f; result.target_pitch =  0.00f; break; // -Y Front (XZ)
        case 3: result.target_yaw =  kPi * 0.5f; result.target_pitch =  0.00f; break; // +Y Back (-XZ)
        case 4: result.target_yaw =  0.00f;      result.target_pitch =  0.00f; break; // +X Right (YZ)
        case 5: result.target_yaw =  kPi;        result.target_pitch =  0.00f; break; // -X Left (-YZ)
        default: break;
    }
    return result;
}

struct ViewerState {
    D3DResources d3d;
    NavCubeResources nav_cube;
    ComPtr<IDXGISwapChain> swap_chain;
    ComPtr<ID3D11Texture2D> msaa_rt;
    ComPtr<ID3D11RenderTargetView> msaa_rtv;
    ComPtr<ID3D11DepthStencilView> msaa_dsv;
    UINT msaa_count = 4;
    UINT msaa_quality = 0;

    // Offscreen 1x Color-ID picking targets
    ComPtr<ID3D11Texture2D> pick_tex;
    ComPtr<ID3D11RenderTargetView> pick_rtv;
    ComPtr<ID3D11DepthStencilView> pick_dsv;
    ComPtr<ID3D11Texture2D> pick_stage;

    HWND main_hwnd = nullptr;
    HWND viewport_hwnd = nullptr;
    HWND tree_header_hwnd = nullptr;
    HWND tree_hwnd = nullptr;
    HWND visibility_hwnd = nullptr;
    HWND slider_hwnd = nullptr;
    HWND label_hwnd = nullptr;
    HFONT ui_font = nullptr;
    HFONT ui_font_bold = nullptr;
    HBRUSH toolbar_brush = nullptr;
    HBRUSH sidebar_brush = nullptr;

    int dpi = 96;
    int toolbar_h = 48;
    int sidebar_w = 264;
    bool show_tree = true;

    OrbitCamera camera;
    BoundingBox bounds;
    float model_radius = 1.0f;
    uint32_t vp_width = 960;
    uint32_t vp_height = 720;

    bool wireframe = false;
    bool show_edges = true;
    bool ortho_mode = true;
    float explode_factor = 0.0f;
    float explode_target = 0.0f;
    bool animating_explode = false;

    // Smooth camera view transition & ViewCube state
    bool animating_camera = false;
    float cam_target_yaw = 0.68f;
    float cam_target_pitch = 0.46f;
    int nav_hovered_face = -1;
    wchar_t pending_axis_key = 0;
    ULONGLONG pending_axis_tick = 0;

    int hovered_btn_id = 0;
    std::vector<uint8_t> selected_parts;
    AssemblyVisibility visibility;
    std::vector<HTREEITEM> node_to_item;
    bool updating_tree_from_3d = false;

    CameraDrag drag;
    POINT last_mouse{0, 0};
    int total_drag_px = 0;

    int Dip(int v) const noexcept { return MulDiv(v, dpi, 96); }

    void GetNavCubeRect(int& out_x, int& out_y, int& out_size) const noexcept {
        out_size = Dip(136);
        const int margin = Dip(12);
        out_x = static_cast<int>(vp_width) - out_size - margin;
        out_y = margin;
    }

    void AnimateCameraTo(float target_yaw, float target_pitch) {
        cam_target_yaw = target_yaw;
        cam_target_pitch = (std::clamp)(target_pitch, -1.54f, 1.54f);
        animating_camera = true;
        if (main_hwnd) {
            SetTimer(main_hwnd, kCamTimerId, 16, nullptr);
        }
    }

    void StopCameraAnimation() noexcept {
        if (animating_camera) {
            animating_camera = false;
            KillTimer(main_hwnd, kCamTimerId);
        }
    }

    static float WrapAngleDiff(float target, float current) noexcept {
        constexpr float kPi = 3.14159265f;
        float d = std::fmod(target - current, 2.0f * kPi);
        if (d > kPi) d -= 2.0f * kPi;
        if (d < -kPi) d += 2.0f * kPi;
        return d;
    }

    void SwitchPlaneView(int plane_kind) {
        // plane_kind: 0 = XY (Top/+Z <-> Bottom/-Z), 1 = XZ (Front/-Y <-> Back/+Y), 2 = YZ (Right/+X <-> Left/-X)
        constexpr float kPi = 3.14159265f;
        if (plane_kind == 0) {
            const bool already_top = (std::fabs(camera.pitch - 1.54f) < 0.15f);
            AnimateCameraTo(-kPi * 0.5f, already_top ? -1.54f : 1.54f);
        } else if (plane_kind == 1) {
            const bool already_front = (std::fabs(camera.pitch) < 0.15f && std::fabs(WrapAngleDiff(-kPi * 0.5f, camera.yaw)) < 0.2f);
            AnimateCameraTo(already_front ? (kPi * 0.5f) : (-kPi * 0.5f), 0.0f);
        } else if (plane_kind == 2) {
            const bool already_right = (std::fabs(camera.pitch) < 0.15f && std::fabs(WrapAngleDiff(0.0f, camera.yaw)) < 0.2f);
            AnimateCameraTo(already_right ? kPi : 0.0f, 0.0f);
        }
    }

    bool IsToggleActive(int ctrl_id) const noexcept {
        switch (ctrl_id) {
            case kBtnTree:    return show_tree;
            case kBtnWire:    return wireframe;
            case kBtnEdges:   return show_edges;
            case kBtnProjection: return ortho_mode;
            case kBtnExplode: return explode_factor > 0.02f || (animating_explode && explode_target > 0.02f);
            default:          return false;
        }
    }

    void InvalidateToolbarButtons() {
        for (int id : {kBtnTree, kBtnProjection, kBtnReset, kBtnIso, kBtnFront, kBtnTop, kBtnRight, kBtnWire, kBtnEdges, kBtnExplode}) {
            if (HWND b = GetDlgItem(main_hwnd, id)) {
                InvalidateRect(b, nullptr, FALSE);
            }
        }
    }

    void UpdateExplodeUi() {
        const int pct = static_cast<int>(std::lround(explode_factor * 100.0f));
        if (slider_hwnd) {
            SendMessageW(slider_hwnd, TBM_SETPOS, TRUE, pct);
        }
        if (label_hwnd) {
            const std::wstring text = L"爆炸 " + std::to_wstring(pct) + L"%  ·  " +
                std::to_wstring(d3d.parts.size()) + L" 部件";
            SetWindowTextW(label_hwnd, text.c_str());
        }
        if (HWND b = GetDlgItem(main_hwnd, kBtnExplode)) {
            InvalidateRect(b, nullptr, FALSE);
        }
    }

    void SetExplodeImmediate(float val) {
        animating_explode = false;
        if (main_hwnd) KillTimer(main_hwnd, kAnimTimerId);
        explode_factor = (std::clamp)(val, 0.0f, 1.0f);
        explode_target = explode_factor;
        UpdateExplodeUi();
        RenderNow();
    }

    void ToggleExplodeAnimated() {
        explode_target = (explode_factor < 0.05f) ? 0.65f : 0.0f;
        animating_explode = true;
        if (main_hwnd) {
            SetTimer(main_hwnd, kAnimTimerId, 16, nullptr);
        }
        InvalidateToolbarButtons();
    }

    void SelectTreeNode(int32_t node_idx) {
        selected_parts.assign(d3d.parts.size(), 0);
        if (node_idx >= 0 && static_cast<size_t>(node_idx) < d3d.tree_nodes.size()) {
            const auto& node = d3d.tree_nodes[node_idx];
            if (node.part_index >= 0 && static_cast<size_t>(node.part_index) < selected_parts.size()) {
                selected_parts[node.part_index] = 1;
            } else {
                // Assembly / group node: highlight every descendant part under this node.
                for (size_t pi = 0; pi < d3d.parts.size(); ++pi) {
                    int32_t cur = d3d.parts[pi].tree_node_index;
                    int guard = 0;
                    while (cur >= 0 && static_cast<size_t>(cur) < d3d.tree_nodes.size() && guard++ < 64) {
                        if (cur == node_idx) {
                            selected_parts[pi] = 1;
                            break;
                        }
                        cur = d3d.tree_nodes[cur].parent_index;
                    }
                }
            }
        }
        UpdateVisibilityButton();
        RenderNow();
    }

    void SelectPartFrom3D(int32_t part_idx) {
        selected_parts.assign(d3d.parts.size(), 0);
        HTREEITEM target_item = nullptr;
        if (part_idx >= 0 && static_cast<size_t>(part_idx) < d3d.parts.size()) {
            selected_parts[part_idx] = 1;
            const int32_t node_idx = d3d.parts[part_idx].tree_node_index;
            if (node_idx >= 0 && static_cast<size_t>(node_idx) < node_to_item.size()) {
                target_item = node_to_item[node_idx];
            }
        }
        if (tree_hwnd) {
            updating_tree_from_3d = true;
            TreeView_SelectItem(tree_hwnd, target_item);
            if (target_item) {
                TreeView_EnsureVisible(tree_hwnd, target_item);
            }
            updating_tree_from_3d = false;
        }
        UpdateVisibilityButton();
        RenderNow();
    }

    void UpdateVisibilityButton() {
        if (!visibility_hwnd) return;
        const auto state = visibility.SelectionState(selected_parts);
        SetWindowTextW(visibility_hwnd, state == VisibilityState::Hidden ? L"显示" : L"隐藏");
        EnableWindow(visibility_hwnd, state != VisibilityState::None);
    }

    std::wstring TreeLabel(size_t index) const {
        std::wstring label = Utf8ToWideStr(d3d.tree_nodes[index].name);
        if (label.empty()) label = L"Node " + std::to_wstring(index + 1);
        if (const auto* status = VisibilityStatus(visibility.NodeState(index))) {
            label += L"（";
            label += status;
            label += L"）";
        }
        return label;
    }

    void ToggleSelectionVisibility() {
        if (!visibility.Toggle(selected_parts, d3d.parts, d3d.tree_nodes)) return;
        RefreshVisibility();
    }

    void HideParts(bool all) {
        if (all ? visibility.ToggleAll(d3d.parts, d3d.tree_nodes)
                : visibility.HideSelection(selected_parts, d3d.parts, d3d.tree_nodes)) {
            RefreshVisibility();
        }
    }

    void RefreshVisibility() {
        for (size_t i = 0; i < node_to_item.size(); ++i) {
            if (!node_to_item[i]) continue;
            auto label = TreeLabel(i);
            TVITEMW item{};
            item.mask = TVIF_TEXT;
            item.hItem = node_to_item[i];
            item.pszText = label.data();
            TreeView_SetItem(tree_hwnd, &item);
        }
        UpdateVisibilityButton();
        RenderNow();
    }

    int32_t PickPartAtPixel(int px, int py) {
        if (!d3d.device || !d3d.ctx || !pick_rtv || !pick_dsv || !pick_stage || !pick_tex) return -1;
        if (px < 0 || py < 0 || static_cast<uint32_t>(px) >= vp_width || static_cast<uint32_t>(py) >= vp_height) return -1;

        const float clear_zero[4] = {0, 0, 0, 0};
        d3d.ctx->ClearRenderTargetView(pick_rtv.Get(), clear_zero);
        d3d.ctx->ClearDepthStencilView(pick_dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(vp_width);
        vp.Height = static_cast<float>(vp_height);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        d3d.ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* prtv = pick_rtv.Get();
        d3d.ctx->OMSetRenderTargets(1, &prtv, pick_dsv.Get());
        d3d.ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        d3d.ctx->OMSetDepthStencilState(d3d.ds_enabled.Get(), 0);
        d3d.ctx->RSSetState(d3d.rs_solid.Get());

        const float clamped_explode = (std::clamp)(explode_factor, 0.0f, 1.0f);
        const CameraFrame frame = camera.BuildFrame(static_cast<float>(vp_width) / static_cast<float>(vp_height), model_radius, clamped_explode, ortho_mode);
        const bool exploded = clamped_explode > 1e-4f && d3d.parts.size() > 1u;
        const float explode_scale = clamped_explode * model_radius * 1.15f;

        d3d.ctx->IASetInputLayout(d3d.mesh_layout.Get());
        const UINT stride = sizeof(CadVertex);
        const UINT offset = 0;
        ID3D11Buffer* vb = d3d.mesh_vb.Get();
        d3d.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        d3d.ctx->IASetIndexBuffer(d3d.mesh_ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        d3d.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3d.ctx->VSSetShader(d3d.mesh_vs.Get(), nullptr, 0);
        d3d.ctx->PSSetShader(d3d.pick_ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {d3d.scene_cb.Get()};
        d3d.ctx->VSSetConstantBuffers(0, 1, cbs);
        d3d.ctx->PSSetConstantBuffers(0, 1, cbs);

        for (size_t i = 0; i < d3d.parts.size(); ++i) {
            const auto& part = d3d.parts[i];
            if (part.index_count == 0 || visibility.PartHidden(i)) continue;
            const uint32_t id = static_cast<uint32_t>(i + 1u);
            const XMFLOAT4 id_col{
                static_cast<float>(id & 0xFFu) / 255.0f,
                static_cast<float>((id >> 8u) & 0xFFu) / 255.0f,
                static_cast<float>((id >> 16u) & 0xFFu) / 255.0f,
                1.0f,
            };
            UploadPartConstants(d3d, frame, ComputePartWorld(part, exploded, explode_scale), 0.0f, id_col);
            d3d.ctx->DrawIndexed(part.index_count, part.index_start, 0);
        }

        D3D11_BOX box{static_cast<UINT>(px), static_cast<UINT>(py), 0u, static_cast<UINT>(px + 1), static_cast<UINT>(py + 1), 1u};
        d3d.ctx->CopySubresourceRegion(pick_stage.Get(), 0, 0, 0, 0, pick_tex.Get(), 0, &box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3d.ctx->Map(pick_stage.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return -1;
        const auto* px_bytes = static_cast<const uint8_t*>(mapped.pData);
        const uint32_t picked_id = static_cast<uint32_t>(px_bytes[0]) |
            (static_cast<uint32_t>(px_bytes[1]) << 8u) |
            (static_cast<uint32_t>(px_bytes[2]) << 16u);
        d3d.ctx->Unmap(pick_stage.Get(), 0);

        if (picked_id == 0 || picked_id > d3d.parts.size()) return -1;
        return static_cast<int32_t>(picked_id - 1u);
    }

    bool RecreateTargets(uint32_t w, uint32_t h) {
        if (w == 0 || h == 0 || !swap_chain || !d3d.device) return false;
        vp_width = w;
        vp_height = h;
        msaa_rt.Reset();
        msaa_rtv.Reset();
        msaa_dsv.Reset();
        pick_tex.Reset();
        pick_rtv.Reset();
        pick_dsv.Reset();
        d3d.ctx->OMSetRenderTargets(0, nullptr, nullptr);

        if (FAILED(swap_chain->ResizeBuffers(0, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
            return false;
        }

        // High-quality MSAA render target (8x or 4x) resolved cleanly to the swapchain backbuffer.
        D3D11_TEXTURE2D_DESC rt_desc{};
        rt_desc.Width = w;
        rt_desc.Height = h;
        rt_desc.MipLevels = 1;
        rt_desc.ArraySize = 1;
        rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rt_desc.SampleDesc.Count = msaa_count;
        rt_desc.SampleDesc.Quality = msaa_quality;
        rt_desc.Usage = D3D11_USAGE_DEFAULT;
        rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(d3d.device->CreateTexture2D(&rt_desc, nullptr, &msaa_rt)) ||
            FAILED(d3d.device->CreateRenderTargetView(msaa_rt.Get(), nullptr, &msaa_rtv))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC depth_desc = rt_desc;
        depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> depth_tex;
        if (FAILED(d3d.device->CreateTexture2D(&depth_desc, nullptr, &depth_tex)) ||
            FAILED(d3d.device->CreateDepthStencilView(depth_tex.Get(), nullptr, &msaa_dsv))) {
            return false;
        }

        // 1x non-MSAA picking render target + depth + 1x1 staging texture.
        D3D11_TEXTURE2D_DESC p_desc{};
        p_desc.Width = w;
        p_desc.Height = h;
        p_desc.MipLevels = 1;
        p_desc.ArraySize = 1;
        p_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        p_desc.SampleDesc.Count = 1;
        p_desc.Usage = D3D11_USAGE_DEFAULT;
        p_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(d3d.device->CreateTexture2D(&p_desc, nullptr, &pick_tex))) {
            d3d.device->CreateRenderTargetView(pick_tex.Get(), nullptr, &pick_rtv);
        }
        p_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        p_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> p_depth;
        if (SUCCEEDED(d3d.device->CreateTexture2D(&p_desc, nullptr, &p_depth))) {
            d3d.device->CreateDepthStencilView(p_depth.Get(), nullptr, &pick_dsv);
        }
        if (!pick_stage) {
            D3D11_TEXTURE2D_DESC st_desc{};
            st_desc.Width = 1;
            st_desc.Height = 1;
            st_desc.MipLevels = 1;
            st_desc.ArraySize = 1;
            st_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            st_desc.SampleDesc.Count = 1;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d3d.device->CreateTexture2D(&st_desc, nullptr, &pick_stage);
        }
        return true;
    }

    void RenderNow() {
        if (!msaa_rt || !msaa_rtv || !msaa_dsv || !swap_chain) return;
        DrawFrame(d3d, msaa_rtv.Get(), msaa_dsv.Get(), vp_width, vp_height,
            camera, model_radius, wireframe, show_edges, explode_factor, &selected_parts,
            false, ortho_mode, 0, visibility.HiddenParts());

        int cx = 0, cy = 0, csize = 0;
        GetNavCubeRect(cx, cy, csize);
        if (cx >= 0 && cy >= 0) {
            DrawNavCube(d3d, nav_cube, msaa_rtv.Get(), msaa_dsv.Get(), cx, cy, csize, camera, nav_hovered_face);
        }

        ComPtr<ID3D11Texture2D> backbuffer;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
            if (msaa_count > 1) {
                d3d.ctx->ResolveSubresource(backbuffer.Get(), 0, msaa_rt.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
            } else {
                d3d.ctx->CopyResource(backbuffer.Get(), msaa_rt.Get());
            }
        }
        swap_chain->Present(1, 0);
    }

    void LayoutChildren(int client_w, int client_h) {
        const int content_y = toolbar_h + 1;
        const int content_h = (std::max)(1, client_h - content_y);
        const int left_w = show_tree ? (std::min)(sidebar_w, (std::max)(160, client_w / 3)) : 0;
        const int hdr_h = Dip(32);
        const int visibility_w = Dip(54);

        if (tree_header_hwnd) {
            ShowWindow(tree_header_hwnd, show_tree ? SW_SHOW : SW_HIDE);
            if (show_tree) {
                MoveWindow(tree_header_hwnd, 0, content_y, left_w - visibility_w - Dip(12), hdr_h, TRUE);
            }
        }
        if (visibility_hwnd) {
            ShowWindow(visibility_hwnd, show_tree ? SW_SHOW : SW_HIDE);
            if (show_tree) {
                MoveWindow(visibility_hwnd, left_w - visibility_w - Dip(8), content_y + Dip(3),
                    visibility_w, hdr_h - Dip(6), TRUE);
            }
        }
        if (tree_hwnd) {
            ShowWindow(tree_hwnd, show_tree ? SW_SHOW : SW_HIDE);
            if (show_tree) {
                MoveWindow(tree_hwnd, 0, content_y + hdr_h, left_w - 1, (std::max)(1, content_h - hdr_h), TRUE);
            }
        }
        if (viewport_hwnd) {
            const int vp_w = (std::max)(1, client_w - left_w);
            MoveWindow(viewport_hwnd, left_w, content_y, vp_w, content_h, TRUE);
            RecreateTargets(static_cast<uint32_t>(vp_w), static_cast<uint32_t>(content_h));
            RenderNow();
        }
    }

    void PopulateAssemblyTree() {
        if (!tree_hwnd) return;
        TreeView_DeleteAllItems(tree_hwnd);
        node_to_item.assign(d3d.tree_nodes.size(), nullptr);

        for (size_t i = 0; i < d3d.tree_nodes.size(); ++i) {
            const auto& node = d3d.tree_nodes[i];
            HTREEITEM parent = TVI_ROOT;
            if (node.parent_index >= 0 && static_cast<size_t>(node.parent_index) < node_to_item.size() &&
                node_to_item[node.parent_index] != nullptr) {
                parent = node_to_item[node.parent_index];
            }
            std::wstring label = TreeLabel(i);

            TVINSERTSTRUCTW tvi{};
            tvi.hParent = parent;
            tvi.hInsertAfter = TVI_LAST;
            tvi.item.mask = TVIF_TEXT | TVIF_PARAM;
            tvi.item.pszText = label.data();
            tvi.item.lParam = static_cast<LPARAM>(i);
            node_to_item[i] = TreeView_InsertItem(tree_hwnd, &tvi);
        }

        // Expand top two levels so assembly structure is immediately visible.
        for (size_t i = 0; i < d3d.tree_nodes.size(); ++i) {
            if (d3d.tree_nodes[i].part_index < 0 && node_to_item[i]) {
                TreeView_Expand(tree_hwnd, node_to_item[i], TVE_EXPAND);
            }
        }
    }

    void ToggleTree() {
        show_tree = !show_tree;
        RECT rc{};
        GetClientRect(main_hwnd, &rc);
        LayoutChildren(rc.right - rc.left, rc.bottom - rc.top);
        InvalidateToolbarButtons();
        InvalidateRect(main_hwnd, nullptr, TRUE);
    }

    void HandleKey(WPARAM wp) {
        constexpr float kPi = 3.14159265f;
        const ULONGLONG now = GetTickCount64();

        // Two-key plane shortcuts: X+Y (XY Top/-XY Bottom), X+Z (XZ Front/-XZ Back), Y+Z (YZ Right/-YZ Left)
        if (wp == 'X' || wp == 'Y' || wp == 'Z') {
            const wchar_t cur = static_cast<wchar_t>(wp);
            if (pending_axis_key != 0 && pending_axis_key != cur && (now - pending_axis_tick) <= 750ull) {
                const wchar_t a = (std::min)(pending_axis_key, cur);
                const wchar_t b = (std::max)(pending_axis_key, cur);
                pending_axis_key = 0;
                if (a == L'X' && b == L'Y') {
                    SwitchPlaneView(0); // XY
                } else if (a == L'X' && b == L'Z') {
                    SwitchPlaneView(1); // XZ
                } else if (a == L'Y' && b == L'Z') {
                    SwitchPlaneView(2); // YZ
                }
                return;
            }
            pending_axis_key = cur;
            pending_axis_tick = now;
            return;
        }
        pending_axis_key = 0;

        if (wp == VK_ESCAPE) {
            PostMessageW(main_hwnd, WM_CLOSE, 0, 0);
        } else if (wp == 'R') {
            animating_camera = false;
            KillTimer(main_hwnd, kCamTimerId);
            camera.FitBounds(bounds, explode_factor);
            RenderNow();
        } else if (wp == '0' || wp == '7' || wp == VK_NUMPAD0 || wp == VK_NUMPAD7) {
            AnimateCameraTo(0.68f, 0.46f); // Isometric
        } else if (wp == '1' || wp == VK_NUMPAD1) {
            AnimateCameraTo(-kPi * 0.5f, 0.0f);  // Front (XZ)
        } else if (wp == '2' || wp == VK_NUMPAD2) {
            AnimateCameraTo( kPi * 0.5f, 0.0f);  // Back (-XZ)
        } else if (wp == '3' || wp == VK_NUMPAD3) {
            AnimateCameraTo( 0.0f,       0.0f);  // Right (YZ)
        } else if (wp == '4' || wp == VK_NUMPAD4) {
            AnimateCameraTo( kPi,        0.0f);  // Left (-YZ)
        } else if (wp == '5' || wp == VK_NUMPAD5) {
            AnimateCameraTo(-kPi * 0.5f,  1.54f); // Top (XY)
        } else if (wp == '6' || wp == VK_NUMPAD6) {
            AnimateCameraTo(-kPi * 0.5f, -1.54f); // Bottom (-XY)
        } else if (wp == 'W') {
            wireframe = !wireframe;
            InvalidateToolbarButtons();
            RenderNow();
        } else if (wp == 'E') {
            show_edges = !show_edges;
            InvalidateToolbarButtons();
            RenderNow();
        } else if (wp == 'B' || wp == VK_SPACE) {
            ToggleExplodeAnimated();
        } else if (wp == VK_OEM_PLUS || wp == VK_ADD) {
            SetExplodeImmediate(explode_factor + 0.1f);
        } else if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) {
            SetExplodeImmediate(explode_factor - 0.1f);
        }
    }
};

// Subclass proc for toolbar pill buttons to get smooth hover enter/leave tracking.
LRESULT CALLBACK FluentButtonSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref_data) {
    auto* state = reinterpret_cast<ViewerState*>(ref_data);
    const int id = GetDlgCtrlID(hwnd);
    if (msg == WM_MOUSEMOVE) {
        if (state && state->hovered_btn_id != id) {
            state->hovered_btn_id = id;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if (msg == WM_MOUSELEAVE) {
        if (state && state->hovered_btn_id == id) {
            state->hovered_btn_id = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void PaintFluentButton(const ViewerState& state, const DRAWITEMSTRUCT& dis) {
    HDC hdc = dis.hDC;
    RECT rc = dis.rcItem;
    const int id = static_cast<int>(dis.CtlID);
    const bool pressed = (dis.itemState & ODS_SELECTED) != 0;
    const bool hovered = (state.hovered_btn_id == id);
    const bool active = state.IsToggleActive(id);

    // Fill outer background cleanly so rounded corners blend seamlessly into toolbar.
    FillRect(hdc, &rc, state.toolbar_brush);

    COLORREF bg = kColBtnBg;
    COLORREF border = kColBorder;
    COLORREF text_col = kColTextPrimary;

    if (active) {
        bg = pressed ? kColBtnActiveHover : (hovered ? kColBtnActiveHover : kColBtnActiveBg);
        border = bg;
        text_col = RGB(255, 255, 255);
    } else if (pressed) {
        bg = kColBtnPressBg;
        border = kColBtnHoverBorder;
    } else if (hovered) {
        bg = kColBtnHoverBg;
        border = kColBtnHoverBorder;
    }

    const int radius = state.Dip(7);
    HBRUSH fill_br = CreateSolidBrush(bg);
    HPEN border_pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ old_br = SelectObject(hdc, fill_br);
    HGDIOBJ old_pen = SelectObject(hdc, border_pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(fill_br);
    DeleteObject(border_pen);

    wchar_t text[64]{};
    GetWindowTextW(dis.hwndItem, text, 64);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, text_col);
    HGDIOBJ old_font = SelectObject(hdc, active ? state.ui_font_bold : state.ui_font);
    DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, old_font);
}

LRESULT CALLBACK ViewportWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* state = reinterpret_cast<ViewerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!state) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            state->RenderNow();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDBLCLK:
            if ((wp & (MK_RBUTTON | MK_MBUTTON)) == 0) {
                state->StopCameraAnimation();
                state->camera.FitBounds(state->bounds, state->explode_factor);
                state->RenderNow();
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            const uint32_t button = msg == WM_LBUTTONDOWN ? MK_LBUTTON :
                msg == WM_RBUTTONDOWN ? MK_RBUTTON : MK_MBUTTON;
            if (state->drag.Begin(button, MK_LBUTTON, (wp & MK_SHIFT) != 0)) {
                SetFocus(hwnd);
                if (GetCapture() != hwnd) SetCapture(hwnd);
                state->last_mouse = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                state->total_drag_px = 0;
                if (state->drag.pan) state->StopCameraAnimation();
            }
            return 0;
        }
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_MBUTTONUP: {
            const uint32_t button = msg == WM_LBUTTONUP ? MK_LBUTTON :
                msg == WM_RBUTTONUP ? MK_RBUTTON : MK_MBUTTON;
            if (state->drag.button != button) return 0;
            const bool was_click = !state->drag.pan && state->total_drag_px <= 4;
            const POINT up_pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            state->drag = {};
            if (GetCapture() == hwnd) ReleaseCapture();
            if (was_click) {
                int cx = 0, cy = 0, csize = 0;
                state->GetNavCubeRect(cx, cy, csize);
                const NavCubeHit nh = HitTestNavCube(up_pt.x, up_pt.y, cx, cy, csize, state->camera);
                if (nh.hit) {
                    state->AnimateCameraTo(nh.target_yaw, nh.target_pitch);
                } else {
                    const int32_t picked = state->PickPartAtPixel(up_pt.x, up_pt.y);
                    state->SelectPartFrom3D(picked);
                }
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            state->drag = {};
            return 0;
        case WM_CANCELMODE:
            state->drag = {};
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        case WM_MOUSEMOVE: {
            const POINT cur{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            const int idx = cur.x - state->last_mouse.x;
            const int idy = cur.y - state->last_mouse.y;
            state->total_drag_px += std::abs(idx) + std::abs(idy);
            const float dx = static_cast<float>(idx);
            const float dy = static_cast<float>(idy);
            state->last_mouse = cur;
            if (state->drag.button != 0 && (wp & state->drag.button) == 0) {
                state->drag = {};
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            if (state->drag.button != 0 && state->drag.pan) {
                state->camera.Pan(dx, dy, state->vp_height);
                state->RenderNow();
            } else if (state->drag.button != 0) {
                state->StopCameraAnimation();
                state->camera.yaw -= dx * 0.008f;
                state->camera.pitch = (std::clamp)(state->camera.pitch + dy * 0.008f, -1.54f, 1.54f);
                state->RenderNow();
            } else {
                int cx = 0, cy = 0, csize = 0;
                state->GetNavCubeRect(cx, cy, csize);
                const NavCubeHit nh = HitTestNavCube(cur.x, cur.y, cx, cy, csize, state->camera);
                const int next_hover = nh.hit ? nh.face : -1;
                if (next_hover != state->nav_hovered_face) {
                    state->nav_hovered_face = next_hover;
                    state->RenderNow();
                }
            }
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && state->nav_hovered_face >= 0) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            const float factor = delta > 0 ? 0.88f : 1.136f;
            state->camera.distance = (std::clamp)(state->camera.distance * factor, state->model_radius * 0.2f, state->model_radius * 40.0f);
            state->RenderNow();
            return 0;
        }
        case WM_KEYDOWN:
            state->HandleKey(wp);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* state = reinterpret_cast<ViewerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!state) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
        case WM_DRAWITEM: {
            const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (dis && dis->CtlType == ODT_BUTTON) {
                PaintFluentButton(*state, *dis);
                return TRUE;
            }
            return FALSE;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            RECT tb{0, 0, rc.right, state->toolbar_h};
            FillRect(hdc, &tb, state->toolbar_brush);
            HPEN pen = CreatePen(PS_SOLID, 1, kColBorder);
            HGDIOBJ old_pen = SelectObject(hdc, pen);
            // Crisp 1px bottom border under toolbar
            MoveToEx(hdc, 0, state->toolbar_h, nullptr);
            LineTo(hdc, rc.right, state->toolbar_h);
            // Crisp 1px vertical separator right of Assembly Tree sidebar
            if (state->show_tree) {
                const int left_w = (std::min)(state->sidebar_w, (std::max)(160, static_cast<int>(rc.right) / 3));
                MoveToEx(hdc, left_w - 1, state->toolbar_h + 1, nullptr);
                LineTo(hdc, left_w - 1, rc.bottom);
            }
            SelectObject(hdc, old_pen);
            DeleteObject(pen);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lp));
            if (id == kTreeHeader) {
                SetBkColor(hdc, kColSidebarBg);
                SetTextColor(hdc, kColTextPrimary);
                return reinterpret_cast<LRESULT>(state->sidebar_brush);
            }
            SetBkColor(hdc, kColToolbarBg);
            SetTextColor(hdc, kColTextMuted);
            return reinterpret_cast<LRESULT>(state->toolbar_brush);
        }
        case WM_NOTIFY: {
            const auto* hdr = reinterpret_cast<const NMHDR*>(lp);
            if (!hdr) return 0;
            if (hdr->idFrom == kTreeView && hdr->code == TVN_SELCHANGEDW) {
                if (!state->updating_tree_from_3d) {
                    const auto* nmtv = reinterpret_cast<const NMTREEVIEWW*>(lp);
                    const int32_t node_idx = static_cast<int32_t>(nmtv->itemNew.lParam);
                    state->SelectTreeNode(node_idx);
                }
                return 0;
            }
            if (hdr->idFrom == kTreeView && hdr->code == TVN_KEYDOWN) {
                const auto* tvkd = reinterpret_cast<const NMTVKEYDOWN*>(lp);
                state->HandleKey(tvkd->wVKey);
                return 0;
            }
            if (hdr->idFrom == kSliderExplode && hdr->code == NM_CUSTOMDRAW) {
                auto* cd = reinterpret_cast<LPNMCUSTOMDRAW>(lp);
                if (cd->dwDrawStage == CDDS_PREPAINT) {
                    return CDRF_NOTIFYITEMDRAW;
                }
                if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                    if (cd->dwItemSpec == TBCD_TICS) {
                        return CDRF_SKIPDEFAULT;
                    }
                    if (cd->dwItemSpec == TBCD_CHANNEL) {
                        HDC hdc = cd->hdc;
                        RECT r = cd->rc;
                        const int mid_y = (r.top + r.bottom) / 2;
                        const int h = state->Dip(4);
                        RECT track{r.left, mid_y - h / 2, r.right, mid_y + h / 2 + 1};
                        HBRUSH bg_br = CreateSolidBrush(kColBorder);
                        HPEN null_pen = static_cast<HPEN>(GetStockObject(NULL_PEN));
                        HGDIOBJ ob = SelectObject(hdc, bg_br);
                        HGDIOBJ op = SelectObject(hdc, null_pen);
                        RoundRect(hdc, track.left, track.top, track.right, track.bottom, h, h);
                        const int fill_x = track.left + static_cast<int>((track.right - track.left) * state->explode_factor);
                        if (fill_x > track.left + 1) {
                            HBRUSH blue_br = CreateSolidBrush(kColBtnActiveBg);
                            SelectObject(hdc, blue_br);
                            RoundRect(hdc, track.left, track.top, fill_x, track.bottom, h, h);
                            SelectObject(hdc, bg_br);
                            DeleteObject(blue_br);
                        }
                        SelectObject(hdc, ob);
                        SelectObject(hdc, op);
                        DeleteObject(bg_br);
                        return CDRF_SKIPDEFAULT;
                    }
                    if (cd->dwItemSpec == TBCD_THUMB) {
                        HDC hdc = cd->hdc;
                        RECT r = cd->rc;
                        const int cx = (r.left + r.right) / 2;
                        const int cy = (r.top + r.bottom) / 2;
                        const int rad = state->Dip(7);
                        HBRUSH thumb_br = CreateSolidBrush(kColBtnActiveBg);
                        HPEN rim_pen = CreatePen(PS_SOLID, state->Dip(2), RGB(255, 255, 255));
                        HGDIOBJ ob = SelectObject(hdc, thumb_br);
                        HGDIOBJ op = SelectObject(hdc, rim_pen);
                        Ellipse(hdc, cx - rad, cy - rad, cx + rad, cy + rad);
                        SelectObject(hdc, ob);
                        SelectObject(hdc, op);
                        DeleteObject(thumb_br);
                        DeleteObject(rim_pen);
                        return CDRF_SKIPDEFAULT;
                    }
                }
                return CDRF_DODEFAULT;
            }
            return 0;
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                state->LayoutChildren(LOWORD(lp), HIWORD(lp));
            }
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            switch (id) {
                case kBtnTree:    state->ToggleTree(); break;
                case kBtnProjection:
                    state->ortho_mode = !state->ortho_mode;
                    SetWindowTextW(GetDlgItem(hwnd, kBtnProjection), state->ortho_mode ? L"正交投影" : L"透视投影");
                    state->InvalidateToolbarButtons();
                    state->RenderNow();
                    break;
                case kBtnVisibility:
                    state->ToggleSelectionVisibility();
                    SetFocus(state->tree_hwnd);
                    return 0;
                case kBtnReset:
                    state->SelectPartFrom3D(-1);
                    state->SetExplodeImmediate(0.0f);
                    state->camera.FitBounds(state->bounds, 0.0f);
                    state->RenderNow();
                    break;
                case kBtnIso:     state->HandleKey('0'); break;
                case kBtnFront:   state->SwitchPlaneView(1); break; // XZ (Front / Back)
                case kBtnTop:     state->SwitchPlaneView(0); break; // XY (Top / Bottom)
                case kBtnRight:   state->SwitchPlaneView(2); break; // YZ (Right / Left)
                case kBtnWire:    state->HandleKey('W'); break;
                case kBtnEdges:   state->HandleKey('E'); break;
                case kBtnExplode: state->ToggleExplodeAnimated(); break;
                default: break;
            }
            if (state->viewport_hwnd) SetFocus(state->viewport_hwnd);
            return 0;
        }
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lp) == state->slider_hwnd) {
                const LRESULT pos = SendMessageW(state->slider_hwnd, TBM_GETPOS, 0, 0);
                state->SetExplodeImmediate(static_cast<float>(pos) / 100.0f);
            }
            return 0;
        case WM_TIMER:
            if (wp == kAnimTimerId && state->animating_explode) {
                const float diff = state->explode_target - state->explode_factor;
                if (std::fabs(diff) < 0.008f) {
                    state->explode_factor = state->explode_target;
                    state->animating_explode = false;
                    KillTimer(hwnd, kAnimTimerId);
                } else {
                    state->explode_factor += diff * 0.22f;
                }
                state->UpdateExplodeUi();
                state->RenderNow();
            } else if (wp == kCamTimerId && state->animating_camera) {
                const float dyaw = ViewerState::WrapAngleDiff(state->cam_target_yaw, state->camera.yaw);
                const float dpitch = state->cam_target_pitch - state->camera.pitch;
                if (std::fabs(dyaw) < 0.006f && std::fabs(dpitch) < 0.006f) {
                    state->camera.yaw = state->cam_target_yaw;
                    state->camera.pitch = state->cam_target_pitch;
                    state->animating_camera = false;
                    KillTimer(hwnd, kCamTimerId);
                } else {
                    state->camera.yaw += dyaw * 0.28f;
                    state->camera.pitch += dpitch * 0.28f;
                }
                state->RenderNow();
            }
            return 0;
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT vp_rc{};
            if (state->viewport_hwnd && GetWindowRect(state->viewport_hwnd, &vp_rc) && PtInRect(&vp_rc, pt)) {
                return SendMessageW(state->viewport_hwnd, msg, wp, lp);
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_KEYDOWN:
            state->HandleKey(wp);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kAnimTimerId);
            KillTimer(hwnd, kCamTimerId);
            if (state->ui_font) { DeleteObject(state->ui_font); state->ui_font = nullptr; }
            if (state->ui_font_bold) { DeleteObject(state->ui_font_bold); state->ui_font_bold = nullptr; }
            if (state->toolbar_brush) { DeleteObject(state->toolbar_brush); state->toolbar_brush = nullptr; }
            if (state->sidebar_brush) { DeleteObject(state->sidebar_brush); state->sidebar_brush = nullptr; }
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace

bool RenderOffscreenBgra(
    const CadMesh& mesh,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& out_bgra,
    std::string& error,
    float explode_factor) {
    if (mesh.Empty()) {
        error = "Cannot render empty CAD mesh.";
        return false;
    }
    if (width == 0 || height == 0 || width > 4096u || height > 4096u) {
        error = "Invalid render dimensions.";
        return false;
    }

    D3DResources r;
    if (!CreateDevice(r.device, r.ctx, error)) return false;
    if (!InitPipelineAndGeometry(r, mesh, error)) return false;

    UINT sample_count = 1, msaa_quality = 0;
    QueryBestMsaa(r.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, sample_count, msaa_quality);

    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = width;
    rt_desc.Height = height;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rt_desc.SampleDesc.Count = sample_count;
    rt_desc.SampleDesc.Quality = msaa_quality;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> rt_tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(r.device->CreateTexture2D(&rt_desc, nullptr, &rt_tex)) ||
        FAILED(r.device->CreateRenderTargetView(rt_tex.Get(), nullptr, &rtv))) {
        error = "Failed to create offscreen render target.";
        return false;
    }

    D3D11_TEXTURE2D_DESC depth_desc = rt_desc;
    depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> depth_tex;
    ComPtr<ID3D11DepthStencilView> dsv;
    if (FAILED(r.device->CreateTexture2D(&depth_desc, nullptr, &depth_tex)) ||
        FAILED(r.device->CreateDepthStencilView(depth_tex.Get(), nullptr, &dsv))) {
        error = "Failed to create depth buffer.";
        return false;
    }

    OrbitCamera camera;
    camera.FitBounds(mesh.bounds, explode_factor);
    DrawFrame(r, rtv.Get(), dsv.Get(), width, height, camera, mesh.bounds.Radius(), false, true, explode_factor, nullptr,
        false, true);

    ComPtr<ID3D11Texture2D> resolved_tex = rt_tex;
    if (sample_count > 1) {
        D3D11_TEXTURE2D_DESC res_desc = rt_desc;
        res_desc.SampleDesc.Count = 1;
        res_desc.SampleDesc.Quality = 0;
        res_desc.BindFlags = 0;
        if (FAILED(r.device->CreateTexture2D(&res_desc, nullptr, &resolved_tex))) {
            error = "Failed to create MSAA resolve texture.";
            return false;
        }
        r.ctx->ResolveSubresource(resolved_tex.Get(), 0, rt_tex.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
    }

    D3D11_TEXTURE2D_DESC stage_desc{};
    stage_desc.Width = width;
    stage_desc.Height = height;
    stage_desc.MipLevels = 1;
    stage_desc.ArraySize = 1;
    stage_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    stage_desc.SampleDesc.Count = 1;
    stage_desc.Usage = D3D11_USAGE_STAGING;
    stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(r.device->CreateTexture2D(&stage_desc, nullptr, &staging))) {
        error = "Failed to create staging texture.";
        return false;
    }
    r.ctx->CopyResource(staging.Get(), resolved_tex.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(r.ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        error = "Failed to map staging texture.";
        return false;
    }

    const uint32_t dst_stride = width * 4u;
    out_bgra.resize(static_cast<size_t>(dst_stride) * height);
    const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* src_row = src_base + static_cast<size_t>(y) * mapped.RowPitch;
        uint8_t* dst_row = out_bgra.data() + static_cast<size_t>(y) * dst_stride;
        std::memcpy(dst_row, src_row, dst_stride);
        for (uint32_t x = 0; x < width; ++x) {
            dst_row[static_cast<size_t>(x) * 4u + 3u] = 255u;
        }
    }
    r.ctx->Unmap(staging.Get(), 0);
    return true;
}

bool RunInteractiveViewer(
    const CadMesh& mesh,
    const std::wstring& window_title,
    std::string& error) {
    if (mesh.Empty()) {
        error = "Cannot open viewer for empty mesh.";
        return false;
    }

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_TREEVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    ViewerState state;
    state.bounds = mesh.bounds;
    state.model_radius = mesh.bounds.Radius();
    state.camera.FitBounds(mesh.bounds);
    state.toolbar_brush = CreateSolidBrush(kColToolbarBg);
    state.sidebar_brush = CreateSolidBrush(kColSidebarBg);

    HDC screen_dc = GetDC(nullptr);
    state.dpi = screen_dc ? GetDeviceCaps(screen_dc, LOGPIXELSX) : 96;
    if (screen_dc) ReleaseDC(nullptr, screen_dc);
    state.toolbar_h = state.Dip(48);
    state.sidebar_w = state.Dip(264);

    state.ui_font = CreateFontW(-state.Dip(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    state.ui_font_bold = CreateFontW(-state.Dip(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

    const HINSTANCE hinst = GetModuleHandleW(nullptr);
    constexpr const wchar_t* kMainClass = L"PulseCadViewerMainWindowV2";
    constexpr const wchar_t* kViewportClass = L"PulseCadViewerViewportV2";

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = state.toolbar_brush;
    wc.lpszClassName = kMainClass;
    RegisterClassExW(&wc);

    WNDCLASSEXW vwc{};
    vwc.cbSize = sizeof(vwc);
    vwc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    vwc.lpfnWndProc = ViewportWndProc;
    vwc.hInstance = hinst;
    vwc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    vwc.lpszClassName = kViewportClass;
    RegisterClassExW(&vwc);

    const int init_client_w = state.Dip(1240);
    const int init_client_h = state.Dip(780);
    RECT rc{0, 0, init_client_w, init_client_h};
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, static_cast<UINT>(state.dpi));
    const int win_w = rc.right - rc.left;
    const int win_h = rc.bottom - rc.top;
    const int scr_w = GetSystemMetrics(SM_CXSCREEN);
    const int scr_h = GetSystemMetrics(SM_CYSCREEN);

    state.main_hwnd = CreateWindowExW(
        0, kMainClass, window_title.c_str(),
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        (scr_w - win_w) / 2, (scr_h - win_h) / 2, win_w, win_h,
        nullptr, nullptr, hinst, &state);
    if (!state.main_hwnd) {
        error = "Failed to create interactive viewer main window.";
        return false;
    }

    auto make_btn = [&](const wchar_t* text, int id, int x_dip, int w_dip) {
        HWND b = CreateWindowExW(0, L"BUTTON", text,
            WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
            state.Dip(x_dip), state.Dip(9), state.Dip(w_dip), state.Dip(30),
            state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst, nullptr);
        SetWindowSubclass(b, FluentButtonSubclassProc, 1, reinterpret_cast<DWORD_PTR>(&state));
    };

    int x = 12;
    make_btn(L"装配树 (Shift+T)", kBtnTree, x, 118); x += 124;
    make_btn(L"正交投影", kBtnProjection, x, 78); x += 84;
    make_btn(L"复位 (R)", kBtnReset, x, 70); x += 76;
    make_btn(L"等轴测", kBtnIso, x, 60); x += 66;
    make_btn(L"XZ (正)", kBtnFront, x, 64); x += 70;
    make_btn(L"XY (俯)", kBtnTop, x, 64); x += 70;
    make_btn(L"YZ (右)", kBtnRight, x, 64); x += 74;
    make_btn(L"线框 (W)", kBtnWire, x, 72); x += 78;
    make_btn(L"边线 (E)", kBtnEdges, x, 72); x += 82;
    make_btn(L"爆炸视图 (B)", kBtnExplode, x, 96); x += 104;

    state.slider_hwnd = CreateWindowExW(0, TRACKBAR_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS,
        state.Dip(x), state.Dip(10), state.Dip(165), state.Dip(28),
        state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSliderExplode)), hinst, nullptr);
    SendMessageW(state.slider_hwnd, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
    x += 174;

    state.label_hwnd = CreateWindowExW(0, L"STATIC", L"爆炸 0%",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
        state.Dip(x), state.Dip(9), state.Dip(180), state.Dip(30),
        state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kLabelExplode)), hinst, nullptr);
    SendMessageW(state.label_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font), TRUE);

    // Left Assembly Tree panel
    state.tree_header_hwnd = CreateWindowExW(0, L"STATIC", L"   装配树",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
        0, state.toolbar_h + 1, state.sidebar_w - 1, state.Dip(32),
        state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTreeHeader)), hinst, nullptr);
    SendMessageW(state.tree_header_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font_bold), TRUE);

    state.visibility_hwnd = CreateWindowExW(0, L"BUTTON", L"隐藏",
        WS_CHILD | WS_VISIBLE | WS_DISABLED | BS_PUSHBUTTON, 0, 0, 0, 0, state.main_hwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBtnVisibility)), hinst, nullptr);
    SendMessageW(state.visibility_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font), TRUE);

    state.tree_hwnd = CreateWindowExW(0, WC_TREEVIEWW, L"",
        WS_CHILD | WS_VISIBLE | TVS_HASLINES | TVS_HASBUTTONS | TVS_LINESATROOT | TVS_SHOWSELALWAYS | TVS_FULLROWSELECT,
        0, state.toolbar_h + 1 + state.Dip(32), state.sidebar_w - 1, init_client_h - state.toolbar_h - state.Dip(33),
        state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTreeView)), hinst, nullptr);
    SendMessageW(state.tree_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font), TRUE);
    SetWindowTheme(state.tree_hwnd, L"Explorer", nullptr);
    TreeView_SetItemHeight(state.tree_hwnd, state.Dip(24));
    TreeView_SetBkColor(state.tree_hwnd, kColSidebarBg);

    state.vp_width = static_cast<uint32_t>((std::max)(1, init_client_w - state.sidebar_w));
    state.vp_height = static_cast<uint32_t>((std::max)(1, init_client_h - state.toolbar_h - 1));
    state.viewport_hwnd = CreateWindowExW(
        0, kViewportClass, L"",
        WS_CHILD | WS_VISIBLE,
        state.sidebar_w, state.toolbar_h + 1, static_cast<int>(state.vp_width), static_cast<int>(state.vp_height),
        state.main_hwnd, nullptr, hinst, &state);
    if (!state.viewport_hwnd) {
        DestroyWindow(state.main_hwnd);
        error = "Failed to create 3D viewport child window.";
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sc_desc{};
    sc_desc.BufferCount = 2;
    sc_desc.BufferDesc.Width = state.vp_width;
    sc_desc.BufferDesc.Height = state.vp_height;
    sc_desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.OutputWindow = state.viewport_hwnd;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.Windowed = TRUE;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = E_FAIL;
    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        D3D_FEATURE_LEVEL out_level{};
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            &sc_desc, &state.swap_chain, &state.d3d.device, &out_level, &state.d3d.ctx);
        if (SUCCEEDED(hr)) break;
    }
    if (FAILED(hr)) {
        DestroyWindow(state.main_hwnd);
        error = "Failed to create D3D11 swap chain for interactive viewer.";
        return false;
    }

    QueryBestMsaa(state.d3d.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, state.msaa_count, state.msaa_quality);

    if (!InitPipelineAndGeometry(state.d3d, mesh, error)) {
        DestroyWindow(state.main_hwnd);
        return false;
    }
    InitNavCube(state.d3d.device.Get(), state.nav_cube);

    state.selected_parts.assign(state.d3d.parts.size(), 0);
    state.PopulateAssemblyTree();
    state.UpdateExplodeUi();

    RECT client_rc{};
    GetClientRect(state.main_hwnd, &client_rc);
    state.LayoutChildren(client_rc.right - client_rc.left, client_rc.bottom - client_rc.top);

    ShowWindow(state.main_hwnd, SW_SHOW);
    UpdateWindow(state.main_hwnd);
    SetFocus(state.viewport_hwnd);
    state.RenderNow();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_MENU) >= 0) {
            const bool shift = GetKeyState(VK_SHIFT) < 0;
            const bool hide = msg.wParam == 'H';
            const bool tree = msg.wParam == 'T' && shift;
            if (hide || tree) {
                if ((msg.lParam & (1LL << 30)) == 0) {
                    if (hide) state.HideParts(shift);
                    else state.ToggleTree();
                }
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

namespace {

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

std::string FormatGroupedCount(uint64_t value) {
    std::string s = std::to_string(value);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) {
        s.insert(static_cast<size_t>(i), 1, ',');
    }
    return s;
}

uint32_t ViewportTextBytes(std::string_view utf8) noexcept {
    size_t bytes = (std::min)(utf8.size(), size_t{500});
    while (bytes > 0 && bytes < utf8.size() && (static_cast<uint8_t>(utf8[bytes]) & 0xc0u) == 0x80u) --bytes;
    return static_cast<uint32_t>(bytes);
}

struct IncomingMsg {
    VpMsgKind kind = VpMsgKind::Shutdown;
    std::vector<uint8_t> payload;
};

struct LoadJob {
    uint64_t generation = 0;
    uint64_t request_id = 0;
    std::filesystem::path path;
};

struct LoadedMeshResult {
    uint64_t generation = 0;
    uint64_t request_id = 0;
    WorkerStatus status = WorkerStatus::LoadFailed;
    CadMesh mesh;
    std::string error;
};

struct DCompViewportRunner {
    HANDLE pipe_in = nullptr;
    HANDLE pipe_out = nullptr;
    std::mutex out_mutex;

    D3DResources d3d;
    NavCubeResources nav_cube;
    ComPtr<IDXGISwapChain1> swap_chain;
    HANDLE dcomp_surface = nullptr;
    ComPtr<ID3D11Texture2D> msaa_rt;
    ComPtr<ID3D11RenderTargetView> msaa_rtv;
    ComPtr<ID3D11DepthStencilView> msaa_dsv;
    UINT msaa_count = 4;
    UINT msaa_quality = 0;

    ComPtr<ID3D11Texture2D> pick_tex;
    ComPtr<ID3D11RenderTargetView> pick_rtv;
    ComPtr<ID3D11DepthStencilView> pick_dsv;
    ComPtr<ID3D11Texture2D> pick_stage;

    // Direct2D + DirectWrite overlay for Fluent assembly tree (zero Win32 child HWND)
    ComPtr<ID2D1Factory1> d2d_factory;
    ComPtr<ID2D1Device> d2d_device;
    ComPtr<ID2D1DeviceContext> d2d_ctx;
    ComPtr<IDWriteFactory> dwrite_factory;
    ComPtr<IDWriteTextFormat> font_title;
    ComPtr<IDWriteTextFormat> font_item;
    ComPtr<IDWriteTextFormat> font_small;

    uint32_t vp_width = 800;
    uint32_t vp_height = 600;
    float dpi_scale = 1.0f;
    bool dark_theme = false;
    bool visible = true;

    bool has_mesh = false;
    std::string mesh_format;
    uint32_t mesh_triangles = 0;
    OrbitCamera camera;
    BoundingBox bounds;
    float model_radius = 1.0f;
    bool wireframe = false;
    bool show_edges = true;
    bool ortho_mode = true;
    bool hovered_projection = false;
    float explode_factor = 0.0f;
    float explode_target = 0.0f;
    bool animating_explode = false;
    bool animating_camera = false;
    float cam_target_yaw = 0.68f;
    float cam_target_pitch = 0.46f;
    int nav_hovered_face = -1;
    uint32_t last_cursor_sent = PULSE_VIEWPORT_CURSOR_ARROW;
    bool last_esc_state_sent = false;
    wchar_t pending_axis_key = 0;
    ULONGLONG pending_axis_tick = 0;

    std::vector<uint8_t> selected_parts;
    int32_t selected_part_index = -1;
    AssemblyVisibility visibility;

    // Assembly tree overlay state
    struct TreeRow {
        int32_t node_index = -1;
        int depth = 0;
        bool has_children = false;
        bool collapsed = false;
    };

    float TreeRowTextRight(uint32_t panel_w, VisibilityState state) const noexcept {
        return static_cast<float>(panel_w) - static_cast<float>(Dip(12)) -
            (VisibilityStatus(state) ? static_cast<float>(Dip(54)) : 0.0f);
    }

    float TreeRowArrowX(const TreeRow& row, float text_right) const noexcept {
        const float indent = static_cast<float>(Dip(8)) +
            static_cast<float>((std::min)(row.depth, 8)) * static_cast<float>(Dip(14));
        return (std::min)(indent, text_right - static_cast<float>(Dip(42)));
    }
    std::vector<CadTreeNode> ui_tree_nodes;
    std::vector<uint8_t> tree_collapsed;
    std::vector<TreeRow> visible_tree_rows;
    bool show_tree = false;
    int32_t selected_tree_node = -1;
    int hovered_tree_row = -1;
    bool hovered_tree_toggle = false;
    bool hovered_tree_visibility = false;
    float tree_scroll_y = 0.0f;

    CameraDrag drag;
    float last_x = 0.0f, last_y = 0.0f;
    float total_drag_px = 0.0f;

    std::atomic<bool> stop_requested{false};
    std::optional<uint64_t> active_generation;
    std::atomic<uint64_t> load_request_id{0};

    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<IncomingMsg> inbox;
    std::deque<LoadedMeshResult> loaded_results;

    std::mutex load_mutex;
    std::condition_variable load_cv;
    std::optional<LoadJob> load_job;

    ~DCompViewportRunner() {
        if (dcomp_surface && dcomp_surface != INVALID_HANDLE_VALUE) {
            CloseHandle(dcomp_surface);
            dcomp_surface = nullptr;
        }
    }

    void RequestStop() {
        {
            std::scoped_lock lock(load_mutex, queue_mutex);
            stop_requested.store(true, std::memory_order_release);
        }
        load_cv.notify_all();
        queue_cv.notify_all();
    }

    void ClearScene() {
        has_mesh = false;
        selected_parts.clear();
        selected_part_index = -1;
        selected_tree_node = -1;
        visibility = {};
        drag = {};
        animating_camera = false;
        animating_explode = false;
        nav_hovered_face = -1;
        last_esc_state_sent = false;
        pending_axis_key = 0;
        SendCursorIfChanged(PULSE_VIEWPORT_CURSOR_ARROW);
    }

    bool SendEvent(VpEvtKind kind, const void* payload, uint32_t bytes) {
        std::lock_guard lock(out_mutex);
        VpPipeHeader hdr{kVpPipeMagic, static_cast<uint32_t>(kind), bytes, 0u};
        if (!WriteExactPipe(pipe_out, &hdr, sizeof(hdr))) return false;
        if (bytes > 0 && payload && !WriteExactPipe(pipe_out, payload, bytes)) return false;
        return true;
    }

    void SendStatus(std::optional<uint64_t> generation, uint32_t state, const std::string& message) {
        const uint32_t msg_bytes = ViewportTextBytes(message);
        std::vector<uint8_t> buf(sizeof(VpStatusHeader) + msg_bytes);
        VpStatusHeader hdr{generation.value_or(0), state, msg_bytes, generation ? 1u : 0u, 0u};
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        if (msg_bytes > 0) std::memcpy(buf.data() + sizeof(hdr), message.data(), msg_bytes);
        SendEvent(VpEvtKind::Status, buf.data(), static_cast<uint32_t>(buf.size()));
    }

    void SendCursorIfChanged(uint32_t cursor) {
        if (cursor == last_cursor_sent) return;
        last_cursor_sent = cursor;
        VpCursorPayload p{cursor, 0u};
        SendEvent(VpEvtKind::Cursor, &p, sizeof(p));
    }

    void SyncEscapeState() {
        if (!active_generation) return;
        const bool has_esc = (selected_part_index >= 0) || (selected_tree_node >= 0) ||
            (explode_factor > 0.02f) || (animating_explode && explode_target > 0.02f);
        if (has_esc == last_esc_state_sent) return;
        last_esc_state_sent = has_esc;
        const VpEscapeStatePayload p{*active_generation, has_esc ? 1u : 0u, 0u};
        SendEvent(VpEvtKind::EscapeState, &p, sizeof(p));
    }

    void SendFooter() {
        if (!has_mesh || !active_generation) return;
        std::string status = mesh_format.empty() ? "CAD" : mesh_format;
        status += " · " + FormatGroupedCount(mesh_triangles) + " 面";
        if (d3d.parts.size() > 1u) {
            status += " · " + std::to_string(d3d.parts.size()) + " 部件";
        }
        status += ortho_mode ? " · 正交" : " · 透视";
        const int pct = static_cast<int>(std::lround(explode_factor * 100.0f));
        if (pct > 0) {
            status += " · 爆炸 " + std::to_string(pct) + "%";
        }
        if (wireframe) {
            status += " · 线框";
        }
        if (selected_tree_node >= 0 && static_cast<size_t>(selected_tree_node) < ui_tree_nodes.size()) {
            const std::string& name = ui_tree_nodes[selected_tree_node].name;
            if (!name.empty()) status += " · 选中: " + name;
        } else if (selected_part_index >= 0 && static_cast<size_t>(selected_part_index) < d3d.parts.size()) {
            const std::string& name = d3d.parts[selected_part_index].name;
            if (!name.empty()) status += " · 选中: " + name;
        }
        const auto selection = visibility.SelectionState(selected_parts);
        if (selection == VisibilityState::Hidden) status += " · 已隐藏";
        if (selection == VisibilityState::Mixed) status += " · 部分隐藏";
        if (visibility.AllHidden()) status += " · 全部隐藏";
        const std::string hint = "左键旋转/点选 · 右键平移 · 滚轮缩放 · Shift+T 装配树 · H 隐藏选中 · Shift+H 隐藏/显示全部 · B 爆炸 · W 线框 · 1-6 视图 · R 复位";
        const uint32_t s_len = ViewportTextBytes(status);
        const uint32_t h_len = ViewportTextBytes(hint);
        std::vector<uint8_t> buf(sizeof(VpFooterHeader) + s_len + h_len);
        VpFooterHeader hdr{*active_generation, s_len, h_len};
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        if (s_len > 0) std::memcpy(buf.data() + sizeof(hdr), status.data(), s_len);
        if (h_len > 0) std::memcpy(buf.data() + sizeof(hdr) + s_len, hint.data(), h_len);
        SendEvent(VpEvtKind::Footer, buf.data(), static_cast<uint32_t>(buf.size()));
    }

    int Dip(int v) const noexcept {
        return (std::max)(1, static_cast<int>(std::lround(static_cast<float>(v) * dpi_scale)));
    }

    bool TreeFits() const noexcept {
        return vp_width >= static_cast<uint32_t>(Dip(140) + Dip(24));
    }

    uint32_t TreePanelWidth() const noexcept {
        if (!has_mesh || !show_tree || ui_tree_nodes.empty() || !TreeFits()) return 0u;
        const int preferred = (std::clamp)(static_cast<int>(vp_width * 36u / 100u), Dip(140), Dip(236));
        return (std::min)(static_cast<uint32_t>(preferred), vp_width - static_cast<uint32_t>(Dip(24)));
    }

    D2D1_RECT_F TreePillRect() const noexcept {
        const float pad = static_cast<float>(Dip(12));
        const float w = static_cast<float>(Dip(92));
        const float h = static_cast<float>(Dip(30));
        return D2D1::RectF(pad, pad, pad + w, pad + h);
    }

    D2D1_RECT_F ProjectionRect(uint32_t panel_w) const noexcept {
        const int right = static_cast<int>(vp_width) - Dip(8);
        const int bottom = static_cast<int>(vp_height) - Dip(8);
        const int left = (std::max)(static_cast<int>(panel_w) + Dip(5), right - Dip(96));
        const int top = bottom - Dip(30);
        if (right - left < Dip(54) || top < Dip(4)) return {};
        return D2D1::RectF(static_cast<float>(left), static_cast<float>(top),
                          static_cast<float>(right), static_cast<float>(bottom));
    }

    D2D1_RECT_F TreeCloseBtnRect(uint32_t panel_w) const noexcept {
        const float hdr_h = static_cast<float>(Dip(36));
        const float btn = static_cast<float>(Dip(24));
        const float right = static_cast<float>(panel_w) - static_cast<float>(Dip(8));
        const float top = (hdr_h - btn) * 0.5f;
        return D2D1::RectF(right - btn, top, right, top + btn);
    }

    D2D1_RECT_F TreeVisibilityButtonRect(uint32_t panel_w) const noexcept {
        const auto close = TreeCloseBtnRect(panel_w);
        const float right = close.left - static_cast<float>(Dip(4));
        return D2D1::RectF(right - static_cast<float>(Dip(44)), close.top, right, close.bottom);
    }

    void RecreateTextFormats() {
        if (!dwrite_factory) return;
        font_title.Reset();
        font_item.Reset();
        font_small.Reset();
        auto make_fmt = [&](float dip_px, DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>& out) {
            if (SUCCEEDED(dwrite_factory->CreateTextFormat(
                    L"Segoe UI Variable Text", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                    dip_px * dpi_scale, L"zh-CN", &out)) && out) {
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                ComPtr<IDWriteInlineObject> ellipsis;
                dwrite_factory->CreateEllipsisTrimmingSign(out.Get(), &ellipsis);
                out->SetTrimming(&trim, ellipsis.Get());
            }
        };
        make_fmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, font_title);
        make_fmt(12.5f, DWRITE_FONT_WEIGHT_NORMAL, font_item);
        make_fmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, font_small);
    }

    void InitD2D() {
        if (!d3d.device) return;
        ComPtr<IDXGIDevice> dxgi_dev;
        if (FAILED(d3d.device.As(&dxgi_dev))) return;
        D2D1_FACTORY_OPTIONS opts{};
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                &opts, reinterpret_cast<void**>(d2d_factory.GetAddressOf())))) return;
        if (FAILED(d2d_factory->CreateDevice(dxgi_dev.Get(), &d2d_device))) return;
        if (FAILED(d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2d_ctx))) return;
        d2d_ctx->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        d2d_ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwrite_factory.GetAddressOf()));
        RecreateTextFormats();
    }

    void BuildUiTreeFromMesh() {
        ui_tree_nodes = d3d.tree_nodes;
        if (ui_tree_nodes.empty() && !d3d.parts.empty()) {
            ui_tree_nodes.reserve(d3d.parts.size());
            for (size_t i = 0; i < d3d.parts.size(); ++i) {
                CadTreeNode node{};
                node.parent_index = -1;
                node.part_index = static_cast<int32_t>(i);
                node.name = d3d.parts[i].name.empty() ? ("部件 " + std::to_string(i + 1)) : d3d.parts[i].name;
                node.triangle_count = d3d.parts[i].index_count / 3u;
                d3d.parts[i].tree_node_index = static_cast<int32_t>(i);
                ui_tree_nodes.push_back(std::move(node));
            }
        }
        tree_collapsed.assign(ui_tree_nodes.size(), 0u);
        selected_tree_node = -1;
        hovered_tree_row = -1;
        hovered_tree_toggle = false;
        hovered_tree_visibility = false;
        tree_scroll_y = 0.0f;
        show_tree = (ui_tree_nodes.size() > 1u && vp_width >= static_cast<uint32_t>(Dip(520)));
        RebuildVisibleTreeRows();
    }

    void RebuildVisibleTreeRows() {
        visible_tree_rows.clear();
        const size_t n = ui_tree_nodes.size();
        if (n == 0) return;
        std::vector<std::vector<int32_t>> children(n);
        std::vector<int32_t> roots;
        for (size_t i = 0; i < n; ++i) {
            const int32_t p = ui_tree_nodes[i].parent_index;
            if (p >= 0 && static_cast<size_t>(p) < n && p != static_cast<int32_t>(i)) {
                children[static_cast<size_t>(p)].push_back(static_cast<int32_t>(i));
            } else {
                roots.push_back(static_cast<int32_t>(i));
            }
        }
        std::function<void(int32_t, int)> dfs = [&](int32_t idx, int depth) {
            if (depth > 32) return;
            const bool has_ch = !children[static_cast<size_t>(idx)].empty();
            const bool coll = static_cast<size_t>(idx) < tree_collapsed.size() && tree_collapsed[static_cast<size_t>(idx)] != 0;
            visible_tree_rows.push_back({idx, depth, has_ch, coll});
            if (has_ch && !coll) {
                for (int32_t child : children[static_cast<size_t>(idx)]) dfs(child, depth + 1);
            }
        };
        for (int32_t r : roots) dfs(r, 0);
        ClampTreeScroll();
    }

    void ClampTreeScroll() noexcept {
        const float hdr_h = static_cast<float>(Dip(36));
        const float row_h = static_cast<float>(Dip(28));
        const float view_h = (std::max)(1.0f, static_cast<float>(vp_height) - hdr_h - static_cast<float>(Dip(8)));
        const float total_h = static_cast<float>(visible_tree_rows.size()) * row_h;
        const float max_scroll = (std::max)(0.0f, total_h - view_h);
        tree_scroll_y = (std::clamp)(tree_scroll_y, 0.0f, max_scroll);
    }

    void SelectTreeNode(int32_t node_idx) {
        selected_tree_node = node_idx;
        selected_part_index = -1;
        selected_parts.assign(d3d.parts.size(), 0);
        if (node_idx >= 0 && static_cast<size_t>(node_idx) < ui_tree_nodes.size()) {
            const auto& node = ui_tree_nodes[static_cast<size_t>(node_idx)];
            if (node.part_index >= 0 && static_cast<size_t>(node.part_index) < selected_parts.size()) {
                selected_parts[static_cast<size_t>(node.part_index)] = 1;
                selected_part_index = node.part_index;
            } else {
                for (size_t pi = 0; pi < d3d.parts.size(); ++pi) {
                    int32_t cur = d3d.parts[pi].tree_node_index;
                    int guard = 0;
                    while (cur >= 0 && static_cast<size_t>(cur) < ui_tree_nodes.size() && guard++ < 64) {
                        if (cur == node_idx) {
                            selected_parts[pi] = 1;
                            if (selected_part_index < 0) selected_part_index = static_cast<int32_t>(pi);
                            break;
                        }
                        cur = ui_tree_nodes[static_cast<size_t>(cur)].parent_index;
                    }
                }
            }
        }
        SyncEscapeState();
        SendFooter();
    }

    bool ToggleSelectionVisibility() {
        if (!visibility.Toggle(selected_parts, d3d.parts, ui_tree_nodes)) return false;
        SendFooter();
        return true;
    }

    void RevealPartInTree(int32_t part_idx) {
        selected_tree_node = -1;
        if (part_idx < 0 || static_cast<size_t>(part_idx) >= d3d.parts.size()) return;
        const int32_t node_idx = d3d.parts[static_cast<size_t>(part_idx)].tree_node_index;
        if (node_idx < 0 || static_cast<size_t>(node_idx) >= ui_tree_nodes.size()) return;
        selected_tree_node = node_idx;
        int32_t cur = ui_tree_nodes[static_cast<size_t>(node_idx)].parent_index;
        int guard = 0;
        while (cur >= 0 && static_cast<size_t>(cur) < ui_tree_nodes.size() && guard++ < 64) {
            if (static_cast<size_t>(cur) < tree_collapsed.size()) tree_collapsed[static_cast<size_t>(cur)] = 0u;
            cur = ui_tree_nodes[static_cast<size_t>(cur)].parent_index;
        }
        RebuildVisibleTreeRows();
        for (size_t i = 0; i < visible_tree_rows.size(); ++i) {
            if (visible_tree_rows[i].node_index == node_idx) {
                const float hdr_h = static_cast<float>(Dip(36));
                const float row_h = static_cast<float>(Dip(28));
                const float view_h = (std::max)(1.0f, static_cast<float>(vp_height) - hdr_h - static_cast<float>(Dip(8)));
                const float top = static_cast<float>(i) * row_h;
                if (top < tree_scroll_y) tree_scroll_y = top;
                else if (top + row_h > tree_scroll_y + view_h) tree_scroll_y = top + row_h - view_h;
                ClampTreeScroll();
                break;
            }
        }
    }

    void DrawViewportOverlay(ID3D11Texture2D* backbuffer) {
        if (!has_mesh || !d2d_ctx || !backbuffer || !font_item || !font_title || !font_small) return;
        ComPtr<IDXGISurface> surface;
        if (FAILED(backbuffer->QueryInterface(IID_PPV_ARGS(&surface)))) return;
        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        ComPtr<ID2D1Bitmap1> target;
        if (FAILED(d2d_ctx->CreateBitmapFromDxgiSurface(surface.Get(), &props, &target))) return;

        d2d_ctx->SetTarget(target.Get());
        d2d_ctx->BeginDraw();

        const D2D1_COLOR_F panel_bg = dark_theme ? D2D1::ColorF(0x1B1F27, 0.94f) : D2D1::ColorF(0xF7F9FC, 0.94f);
        const D2D1_COLOR_F border_col = dark_theme ? D2D1::ColorF(0x323A47, 0.9f) : D2D1::ColorF(0xD5DCE8, 0.95f);
        const D2D1_COLOR_F text_primary = dark_theme ? D2D1::ColorF(0xECEFF4, 1.0f) : D2D1::ColorF(0x1A2230, 1.0f);
        const D2D1_COLOR_F text_muted = dark_theme ? D2D1::ColorF(0x9AA5B8, 1.0f) : D2D1::ColorF(0x5E6C80, 1.0f);
        const D2D1_COLOR_F row_hover = dark_theme ? D2D1::ColorF(0xFFFFFF, 0.08f) : D2D1::ColorF(0x1A2230, 0.06f);
        const D2D1_COLOR_F row_sel = dark_theme ? D2D1::ColorF(0x3B82F6, 0.30f) : D2D1::ColorF(0x2563EB, 0.14f);
        const D2D1_COLOR_F accent = dark_theme ? D2D1::ColorF(0x60A5FA, 1.0f) : D2D1::ColorF(0x2563EB, 1.0f);

        ComPtr<ID2D1SolidColorBrush> br_bg, br_border, br_text, br_muted, br_hover, br_sel, br_accent;
        d2d_ctx->CreateSolidColorBrush(panel_bg, &br_bg);
        d2d_ctx->CreateSolidColorBrush(border_col, &br_border);
        d2d_ctx->CreateSolidColorBrush(text_primary, &br_text);
        d2d_ctx->CreateSolidColorBrush(text_muted, &br_muted);
        d2d_ctx->CreateSolidColorBrush(row_hover, &br_hover);
        d2d_ctx->CreateSolidColorBrush(row_sel, &br_sel);
        d2d_ctx->CreateSolidColorBrush(accent, &br_accent);

        const uint32_t panel_w = TreePanelWidth();
        if (panel_w == 0 && !ui_tree_nodes.empty() && TreeFits()) {
            // Collapsed floating pill button at top-left.
            const D2D1_RECT_F pill = TreePillRect();
            const float rad = static_cast<float>(Dip(7));
            d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(pill, rad, rad), br_bg.Get());
            if (hovered_tree_toggle) {
                d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(pill, rad, rad), br_hover.Get());
            }
            d2d_ctx->DrawRoundedRectangle(D2D1::RoundedRect(pill, rad, rad),
                hovered_tree_toggle ? br_accent.Get() : br_border.Get(), 1.0f);
            font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_ctx->DrawTextW(L"装配树", 3, font_small.Get(), pill, br_text.Get());
            font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        } else if (panel_w != 0) {
            const float pw = static_cast<float>(panel_w);
            const float ph = static_cast<float>(vp_height);
            const float hdr_h = static_cast<float>(Dip(36));
            d2d_ctx->FillRectangle(D2D1::RectF(0.0f, 0.0f, pw, ph), br_bg.Get());
            d2d_ctx->DrawLine(D2D1::Point2F(pw - 0.5f, 0.0f), D2D1::Point2F(pw - 0.5f, ph), br_border.Get(), 1.0f);
            d2d_ctx->DrawLine(D2D1::Point2F(0.0f, hdr_h - 0.5f), D2D1::Point2F(pw, hdr_h - 0.5f), br_border.Get(), 1.0f);

            const auto close_rc = TreeCloseBtnRect(panel_w);
            const auto visibility_rc = TreeVisibilityButtonRect(panel_w);
            d2d_ctx->DrawTextW(L"装配树", 3, font_title.Get(),
                D2D1::RectF(static_cast<float>(Dip(12)), 0.0f, visibility_rc.left - static_cast<float>(Dip(4)), hdr_h),
                br_text.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

            const float button_radius = static_cast<float>(Dip(5));
            if (hovered_tree_toggle) {
                d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(close_rc, button_radius, button_radius), br_hover.Get());
            }
            const auto selection = visibility.SelectionState(selected_parts);
            const auto visibility_button = D2D1::RoundedRect(visibility_rc, button_radius, button_radius);
            if (hovered_tree_visibility && selection != VisibilityState::None) {
                d2d_ctx->FillRoundedRectangle(visibility_button, br_hover.Get());
            }
            d2d_ctx->DrawRoundedRectangle(visibility_button, br_border.Get());
            font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_ctx->DrawTextW(selection == VisibilityState::Hidden ? L"显示" : L"隐藏", 2, font_small.Get(),
                visibility_rc, selection == VisibilityState::None ? br_muted.Get() : br_text.Get());
            const wchar_t* close_glyph = L"✕";
            d2d_ctx->DrawTextW(close_glyph, 1, font_small.Get(), close_rc,
                hovered_tree_toggle ? br_text.Get() : br_muted.Get());
            font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

            const float list_top = hdr_h + static_cast<float>(Dip(4));
            const float list_bottom = ph - static_cast<float>(Dip(4));
            const float row_h = static_cast<float>(Dip(28));
            const float arrow_w = static_cast<float>(Dip(16));

            d2d_ctx->PushAxisAlignedClip(D2D1::RectF(0.0f, list_top, pw - 1.0f, list_bottom), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            for (size_t i = 0; i < visible_tree_rows.size(); ++i) {
                const float y = list_top + static_cast<float>(i) * row_h - tree_scroll_y;
                if (y + row_h < list_top) continue;
                if (y > list_bottom) break;

                const auto& row = visible_tree_rows[i];
                const bool is_sel = (row.node_index == selected_tree_node);
                const bool is_hov = (static_cast<int>(i) == hovered_tree_row);
                const D2D1_RECT_F row_rc = D2D1::RectF(static_cast<float>(Dip(4)), y + 1.0f, pw - static_cast<float>(Dip(8)), y + row_h - 1.0f);
                const float rr = static_cast<float>(Dip(5));
                if (is_sel) {
                    d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(row_rc, rr, rr), br_sel.Get());
                    d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(
                        D2D1::RectF(row_rc.left, row_rc.top + static_cast<float>(Dip(5)),
                                    row_rc.left + static_cast<float>(Dip(3)), row_rc.bottom - static_cast<float>(Dip(5))),
                        1.5f, 1.5f), br_accent.Get());
                } else if (is_hov) {
                    d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(row_rc, rr, rr), br_hover.Get());
                }

                const auto node_state = visibility.NodeState(static_cast<size_t>(row.node_index));
                const auto* status = VisibilityStatus(node_state);
                const float text_end = pw - static_cast<float>(Dip(12));
                const float text_right = TreeRowTextRight(panel_w, node_state);
                const float x0 = TreeRowArrowX(row, text_right);
                if (row.has_children) {
                    font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    const wchar_t* glyph = row.collapsed ? L"▸" : L"▾";
                    d2d_ctx->DrawTextW(glyph, 1, font_small.Get(),
                        D2D1::RectF(x0, y, x0 + arrow_w, y + row_h), br_muted.Get());
                    font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                } else {
                    const float cx = x0 + arrow_w * 0.5f;
                    const float cy = y + row_h * 0.5f;
                    const float dot_r = static_cast<float>(Dip(2));
                    d2d_ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), dot_r, dot_r),
                        is_sel ? br_accent.Get() : br_muted.Get());
                }

                const std::wstring name = Utf8ToWideStr(ui_tree_nodes[static_cast<size_t>(row.node_index)].name);
                const D2D1_RECT_F text_rc = D2D1::RectF(x0 + arrow_w + static_cast<float>(Dip(2)), y,
                    text_right, y + row_h);
                d2d_ctx->DrawTextW(name.data(), static_cast<UINT32>(name.size()), font_item.Get(),
                    text_rc, node_state != VisibilityState::Hidden && (is_sel || row.has_children) ? br_text.Get() : br_muted.Get());
                if (status) {
                    font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    d2d_ctx->DrawTextW(status, static_cast<UINT32>(std::wcslen(status)), font_small.Get(),
                        D2D1::RectF(text_right, y, text_end, y + row_h), br_muted.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                }
            }
            d2d_ctx->PopAxisAlignedClip();

            // Subtle scrollbar thumb when content overflows.
            const float view_h = (std::max)(1.0f, list_bottom - list_top);
            const float total_h = static_cast<float>(visible_tree_rows.size()) * row_h;
            if (total_h > view_h + 1.0f) {
                const float thumb_h = (std::max)(static_cast<float>(Dip(24)), view_h * (view_h / total_h));
                const float ratio = tree_scroll_y / (total_h - view_h);
                const float thumb_y = list_top + ratio * (view_h - thumb_h);
                const float sb_w = static_cast<float>(Dip(3));
                d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(
                    D2D1::RectF(pw - sb_w - 3.0f, thumb_y, pw - 3.0f, thumb_y + thumb_h),
                    sb_w * 0.5f, sb_w * 0.5f), br_muted.Get());
            }
        }

        const auto projection = ProjectionRect(panel_w);
        if (projection.right > projection.left) {
            const float radius = static_cast<float>(Dip(7));
            const float middle = (projection.left + projection.right) * 0.5f;
            const auto pill = D2D1::RoundedRect(projection, radius, radius);
            d2d_ctx->FillRoundedRectangle(pill, br_bg.Get());
            d2d_ctx->DrawRoundedRectangle(pill, hovered_projection ? br_accent.Get() : br_border.Get());
            const auto ortho = D2D1::RectF(projection.left + 1, projection.top + 1, middle, projection.bottom - 1);
            const auto perspective = D2D1::RectF(middle, projection.top + 1, projection.right - 1, projection.bottom - 1);
            d2d_ctx->FillRoundedRectangle(D2D1::RoundedRect(ortho_mode ? ortho : perspective, radius, radius), br_sel.Get());
            font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            d2d_ctx->DrawTextW(L"正交", 2, font_small.Get(), ortho, ortho_mode ? br_accent.Get() : br_text.Get());
            d2d_ctx->DrawTextW(L"透视", 2, font_small.Get(), perspective, ortho_mode ? br_text.Get() : br_accent.Get());
            font_small->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        d2d_ctx->EndDraw();
        d2d_ctx->SetTarget(nullptr);
    }

    void GetNavCubeRect(int& out_x, int& out_y, int& out_size) const noexcept {
        const int base = (vp_width < 420u || vp_height < 320u) ? 96 : 128;
        out_size = Dip(base);
        const int margin = Dip(10);
        out_x = static_cast<int>(vp_width) - out_size - margin;
        out_y = margin;
    }

    static float WrapAngleDiff(float target, float current) noexcept {
        constexpr float kPi = 3.14159265f;
        float d = std::fmod(target - current, 2.0f * kPi);
        if (d > kPi) d -= 2.0f * kPi;
        if (d < -kPi) d += 2.0f * kPi;
        return d;
    }

    void AnimateCameraTo(float target_yaw, float target_pitch) noexcept {
        cam_target_yaw = target_yaw;
        cam_target_pitch = (std::clamp)(target_pitch, -1.54f, 1.54f);
        animating_camera = true;
    }

    void SwitchPlaneView(int plane_kind) noexcept {
        constexpr float kPi = 3.14159265f;
        if (plane_kind == 0) {
            const bool already_top = (std::fabs(camera.pitch - 1.54f) < 0.15f);
            AnimateCameraTo(-kPi * 0.5f, already_top ? -1.54f : 1.54f);
        } else if (plane_kind == 1) {
            const bool already_front = (std::fabs(camera.pitch) < 0.15f && std::fabs(WrapAngleDiff(-kPi * 0.5f, camera.yaw)) < 0.2f);
            AnimateCameraTo(already_front ? (kPi * 0.5f) : (-kPi * 0.5f), 0.0f);
        } else if (plane_kind == 2) {
            const bool already_right = (std::fabs(camera.pitch) < 0.15f && std::fabs(WrapAngleDiff(0.0f, camera.yaw)) < 0.2f);
            AnimateCameraTo(already_right ? kPi : 0.0f, 0.0f);
        }
    }

    bool RecreateTargets(uint32_t w, uint32_t h) {
        w = (std::clamp)(w, 16u, 8192u);
        h = (std::clamp)(h, 16u, 8192u);
        if (!swap_chain || !d3d.device) return false;
        vp_width = w;
        vp_height = h;
        msaa_rt.Reset();
        msaa_rtv.Reset();
        msaa_dsv.Reset();
        pick_tex.Reset();
        pick_rtv.Reset();
        pick_dsv.Reset();
        d3d.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        d3d.ctx->Flush();

        if (FAILED(swap_chain->ResizeBuffers(0, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC rt_desc{};
        rt_desc.Width = w;
        rt_desc.Height = h;
        rt_desc.MipLevels = 1;
        rt_desc.ArraySize = 1;
        rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        rt_desc.SampleDesc.Count = msaa_count;
        rt_desc.SampleDesc.Quality = msaa_quality;
        rt_desc.Usage = D3D11_USAGE_DEFAULT;
        rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(d3d.device->CreateTexture2D(&rt_desc, nullptr, &msaa_rt)) ||
            FAILED(d3d.device->CreateRenderTargetView(msaa_rt.Get(), nullptr, &msaa_rtv))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC depth_desc = rt_desc;
        depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> depth_tex;
        if (FAILED(d3d.device->CreateTexture2D(&depth_desc, nullptr, &depth_tex)) ||
            FAILED(d3d.device->CreateDepthStencilView(depth_tex.Get(), nullptr, &msaa_dsv))) {
            return false;
        }

        D3D11_TEXTURE2D_DESC p_desc{};
        p_desc.Width = w;
        p_desc.Height = h;
        p_desc.MipLevels = 1;
        p_desc.ArraySize = 1;
        p_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        p_desc.SampleDesc.Count = 1;
        p_desc.Usage = D3D11_USAGE_DEFAULT;
        p_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (SUCCEEDED(d3d.device->CreateTexture2D(&p_desc, nullptr, &pick_tex))) {
            d3d.device->CreateRenderTargetView(pick_tex.Get(), nullptr, &pick_rtv);
        }
        p_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        p_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> p_depth;
        if (SUCCEEDED(d3d.device->CreateTexture2D(&p_desc, nullptr, &p_depth))) {
            d3d.device->CreateDepthStencilView(p_depth.Get(), nullptr, &pick_dsv);
        }
        if (!pick_stage) {
            D3D11_TEXTURE2D_DESC st_desc{};
            st_desc.Width = 1;
            st_desc.Height = 1;
            st_desc.MipLevels = 1;
            st_desc.ArraySize = 1;
            st_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            st_desc.SampleDesc.Count = 1;
            st_desc.Usage = D3D11_USAGE_STAGING;
            st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d3d.device->CreateTexture2D(&st_desc, nullptr, &pick_stage);
        }
        return true;
    }

    int32_t PickPartAtPixel(int px, int py) {
        if (!has_mesh || !d3d.device || !d3d.ctx || !pick_rtv || !pick_dsv || !pick_stage || !pick_tex) return -1;
        if (px < 0 || py < 0 || static_cast<uint32_t>(px) >= vp_width || static_cast<uint32_t>(py) >= vp_height) return -1;

        const float clear_zero[4] = {0, 0, 0, 0};
        d3d.ctx->ClearRenderTargetView(pick_rtv.Get(), clear_zero);
        d3d.ctx->ClearDepthStencilView(pick_dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);

        const uint32_t vp_left = TreePanelWidth();
        if (static_cast<uint32_t>(px) < vp_left) return -1;
        const uint32_t scene_w = (std::max)(1u, vp_width - vp_left);
        D3D11_VIEWPORT vp{static_cast<float>(vp_left), 0.0f, static_cast<float>(scene_w), static_cast<float>(vp_height), 0.0f, 1.0f};
        d3d.ctx->RSSetViewports(1, &vp);
        ID3D11RenderTargetView* prtv = pick_rtv.Get();
        d3d.ctx->OMSetRenderTargets(1, &prtv, pick_dsv.Get());
        d3d.ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
        d3d.ctx->OMSetDepthStencilState(d3d.ds_enabled.Get(), 0);
        d3d.ctx->RSSetState(d3d.rs_solid.Get());

        const float clamped_explode = (std::clamp)(explode_factor, 0.0f, 1.0f);
        const CameraFrame frame = camera.BuildFrame(
            static_cast<float>(scene_w) / static_cast<float>((std::max)(1u, vp_height)),
            model_radius, clamped_explode, ortho_mode);
        const bool exploded = clamped_explode > 1e-4f && d3d.parts.size() > 1u;
        const float explode_scale = clamped_explode * model_radius * 1.15f;

        d3d.ctx->IASetInputLayout(d3d.mesh_layout.Get());
        const UINT stride = sizeof(CadVertex);
        const UINT offset = 0;
        ID3D11Buffer* vb = d3d.mesh_vb.Get();
        d3d.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        d3d.ctx->IASetIndexBuffer(d3d.mesh_ib.Get(), DXGI_FORMAT_R32_UINT, 0);
        d3d.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d3d.ctx->VSSetShader(d3d.mesh_vs.Get(), nullptr, 0);
        d3d.ctx->PSSetShader(d3d.pick_ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {d3d.scene_cb.Get()};
        d3d.ctx->VSSetConstantBuffers(0, 1, cbs);
        d3d.ctx->PSSetConstantBuffers(0, 1, cbs);

        for (size_t i = 0; i < d3d.parts.size(); ++i) {
            const auto& part = d3d.parts[i];
            if (part.index_count == 0 || visibility.PartHidden(i)) continue;
            const uint32_t id = static_cast<uint32_t>(i + 1u);
            const XMFLOAT4 id_col{
                static_cast<float>(id & 0xFFu) / 255.0f,
                static_cast<float>((id >> 8u) & 0xFFu) / 255.0f,
                static_cast<float>((id >> 16u) & 0xFFu) / 255.0f,
                1.0f,
            };
            UploadPartConstants(d3d, frame, ComputePartWorld(part, exploded, explode_scale), 0.0f, id_col);
            d3d.ctx->DrawIndexed(part.index_count, part.index_start, 0);
        }

        D3D11_BOX box{static_cast<UINT>(px), static_cast<UINT>(py), 0u, static_cast<UINT>(px + 1), static_cast<UINT>(py + 1), 1u};
        d3d.ctx->CopySubresourceRegion(pick_stage.Get(), 0, 0, 0, 0, pick_tex.Get(), 0, &box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3d.ctx->Map(pick_stage.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return -1;
        const auto* px_bytes = static_cast<const uint8_t*>(mapped.pData);
        const uint32_t picked_id = static_cast<uint32_t>(px_bytes[0]) |
            (static_cast<uint32_t>(px_bytes[1]) << 8u) |
            (static_cast<uint32_t>(px_bytes[2]) << 16u);
        d3d.ctx->Unmap(pick_stage.Get(), 0);
        if (picked_id == 0 || picked_id > d3d.parts.size()) return -1;
        return static_cast<int32_t>(picked_id - 1u);
    }

    bool RenderFrame(bool vsync) {
        if (!msaa_rt || !msaa_rtv || !msaa_dsv || !swap_chain) return false;
        const uint32_t vp_left = TreePanelWidth();
        if (has_mesh) {
            DrawFrame(d3d, msaa_rtv.Get(), msaa_dsv.Get(), vp_width, vp_height,
                camera, model_radius, wireframe, show_edges, explode_factor, &selected_parts,
                dark_theme, ortho_mode, vp_left, visibility.HiddenParts());
            int cx = 0, cy = 0, csize = 0;
            GetNavCubeRect(cx, cy, csize);
            if (cx >= static_cast<int>(vp_left) && cy >= 0) {
                DrawNavCube(d3d, nav_cube, msaa_rtv.Get(), msaa_dsv.Get(), cx, cy, csize, camera, nav_hovered_face);
            }
        } else {
            const float clear_color[4] = {
                dark_theme ? 0.11f : 0.88f,
                dark_theme ? 0.12f : 0.91f,
                dark_theme ? 0.15f : 0.95f,
                1.0f
            };
            d3d.ctx->ClearRenderTargetView(msaa_rtv.Get(), clear_color);
        }

        ComPtr<ID3D11Texture2D> backbuffer;
        if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;
        if (msaa_count > 1) {
            d3d.ctx->ResolveSubresource(backbuffer.Get(), 0, msaa_rt.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        } else {
            d3d.ctx->CopyResource(backbuffer.Get(), msaa_rt.Get());
        }
        DrawViewportOverlay(backbuffer.Get());
        return SUCCEEDED(swap_chain->Present(vsync ? 1u : 0u, 0u));
    }

    static bool RectContains(const D2D1_RECT_F& r, float x, float y) noexcept {
        return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
    }

    static uint32_t PointerButtonModifier(uint32_t button) noexcept {
        switch (button) {
            case PULSE_VIEWPORT_BUTTON_LEFT: return PULSE_VIEWPORT_MOD_LBUTTON;
            case PULSE_VIEWPORT_BUTTON_RIGHT: return PULSE_VIEWPORT_MOD_RBUTTON;
            case PULSE_VIEWPORT_BUTTON_MIDDLE: return PULSE_VIEWPORT_MOD_MBUTTON;
            default: return 0;
        }
    }

    bool HandlePointer(const VpPointerPayload& ev) {
        bool dirty = false;
        const uint32_t panel_w = TreePanelWidth();
        const bool in_tree_panel = (panel_w > 0u) && (ev.x >= 0.0f && ev.x < static_cast<float>(panel_w));
        const bool in_collapsed_pill = (panel_w == 0u) && TreeFits() && has_mesh && !ui_tree_nodes.empty() &&
            RectContains(TreePillRect(), ev.x, ev.y);
        const auto projection = ProjectionRect(panel_w);
        const bool in_projection = has_mesh && RectContains(projection, ev.x, ev.y);

        switch (ev.kind) {
            case PULSE_VIEWPORT_POINTER_DBLCLK:
                if (in_tree_panel || in_collapsed_pill || in_projection ||
                    (ev.modifiers & (PULSE_VIEWPORT_MOD_RBUTTON | PULSE_VIEWPORT_MOD_MBUTTON)) != 0) break;
                if (has_mesh && ev.button == PULSE_VIEWPORT_BUTTON_LEFT) {
                    animating_camera = false;
                    camera.FitBounds(bounds, explode_factor);
                    dirty = true;
                }
                break;
            case PULSE_VIEWPORT_POINTER_DOWN: {
                const uint32_t button = PointerButtonModifier(ev.button);
                if (button == 0) break;
                if (button == PULSE_VIEWPORT_MOD_LBUTTON) {
                    if (drag.button != 0) break;
                    if (in_projection) {
                        const bool next_ortho = ev.x < (projection.left + projection.right) * 0.5f;
                        if (ortho_mode == next_ortho) return false;
                        ortho_mode = next_ortho;
                        SendFooter();
                        return true;
                    }
                    if (in_collapsed_pill) {
                        show_tree = true;
                        hovered_tree_toggle = false;
                        hovered_tree_visibility = false;
                        hovered_tree_row = -1;
                        return true;
                    }
                    if (in_tree_panel) {
                        if (RectContains(TreeCloseBtnRect(panel_w), ev.x, ev.y)) {
                            show_tree = false;
                            hovered_tree_toggle = false;
                            hovered_tree_visibility = false;
                            hovered_tree_row = -1;
                            return true;
                        }
                        if (RectContains(TreeVisibilityButtonRect(panel_w), ev.x, ev.y)) {
                            return ToggleSelectionVisibility();
                        }
                        const float hdr_h = static_cast<float>(Dip(36));
                        const float list_top = hdr_h + static_cast<float>(Dip(4));
                        const float row_h = static_cast<float>(Dip(28));
                        if (ev.y >= list_top) {
                            const int idx = static_cast<int>(std::floor((ev.y - list_top + tree_scroll_y) / row_h));
                            if (idx >= 0 && static_cast<size_t>(idx) < visible_tree_rows.size()) {
                                const auto& row = visible_tree_rows[static_cast<size_t>(idx)];
                                const auto node_state = visibility.NodeState(static_cast<size_t>(row.node_index));
                                const float arrow_x = TreeRowArrowX(row, TreeRowTextRight(panel_w, node_state));
                                if (row.has_children && ev.x >= arrow_x - 4.0f && ev.x <= arrow_x + static_cast<float>(Dip(18))) {
                                    tree_collapsed[static_cast<size_t>(row.node_index)] = row.collapsed ? 0u : 1u;
                                    RebuildVisibleTreeRows();
                                } else {
                                    SelectTreeNode(row.node_index);
                                }
                                return true;
                            }
                        }
                        return false;
                    }
                } else if (in_tree_panel || in_collapsed_pill || in_projection) {
                    break;
                }
                if (drag.Begin(button, PULSE_VIEWPORT_MOD_LBUTTON, (ev.modifiers & PULSE_VIEWPORT_MOD_SHIFT) != 0)) {
                    last_x = ev.x;
                    last_y = ev.y;
                    total_drag_px = 0.0f;
                    if (drag.pan) {
                        animating_camera = false;
                        SendCursorIfChanged(PULSE_VIEWPORT_CURSOR_SIZEALL);
                    }
                }
                break;
            }
            case PULSE_VIEWPORT_POINTER_UP: {
                if (drag.button == 0 || drag.button != PointerButtonModifier(ev.button)) break;
                const bool was_click = !drag.pan && total_drag_px <= 4.5f;
                drag = {};
                SendCursorIfChanged(nav_hovered_face >= 0 ? PULSE_VIEWPORT_CURSOR_HAND : PULSE_VIEWPORT_CURSOR_ARROW);
                if (was_click && has_mesh && !in_tree_panel && !in_collapsed_pill && !in_projection) {
                    int cx = 0, cy = 0, csize = 0;
                    GetNavCubeRect(cx, cy, csize);
                    const NavCubeHit nh = HitTestNavCube(
                        static_cast<int>(std::lround(ev.x)), static_cast<int>(std::lround(ev.y)),
                        cx, cy, csize, camera);
                    if (nh.hit) {
                        AnimateCameraTo(nh.target_yaw, nh.target_pitch);
                    } else {
                        const int32_t picked = PickPartAtPixel(
                            static_cast<int>(std::lround(ev.x)), static_cast<int>(std::lround(ev.y)));
                        selected_parts.assign(d3d.parts.size(), 0);
                        selected_part_index = picked;
                        if (picked >= 0 && static_cast<size_t>(picked) < selected_parts.size()) {
                            selected_parts[static_cast<size_t>(picked)] = 1;
                        }
                        RevealPartInTree(picked);
                        SyncEscapeState();
                        SendFooter();
                    }
                    dirty = true;
                }
                break;
            }
            case PULSE_VIEWPORT_POINTER_MOVE: {
                const float dx = ev.x - last_x;
                const float dy = ev.y - last_y;
                total_drag_px += std::fabs(dx) + std::fabs(dy);
                last_x = ev.x;
                last_y = ev.y;
                if ((ev.modifiers & drag.button) == 0) drag = {};
                if (drag.button != 0 && has_mesh) {
                    animating_camera = false;
                    if (drag.pan) {
                        camera.Pan(dx, dy, vp_height);
                    } else {
                        camera.yaw -= dx * 0.008f;
                        camera.pitch = (std::clamp)(camera.pitch + dy * 0.008f, -1.54f, 1.54f);
                    }
                    dirty = true;
                } else if (has_mesh) {
                    bool next_toggle_hover = false;
                    bool next_visibility_hover = false;
                    int next_row_hover = -1;
                    if (in_collapsed_pill) {
                        next_toggle_hover = true;
                    } else if (in_tree_panel) {
                        if (RectContains(TreeCloseBtnRect(panel_w), ev.x, ev.y)) {
                            next_toggle_hover = true;
                        } else if (RectContains(TreeVisibilityButtonRect(panel_w), ev.x, ev.y)) {
                            next_visibility_hover = visibility.SelectionState(selected_parts) != VisibilityState::None;
                        } else {
                            const float list_top = static_cast<float>(Dip(36)) + static_cast<float>(Dip(4));
                            const float row_h = static_cast<float>(Dip(28));
                            if (ev.y >= list_top) {
                                const int idx = static_cast<int>(std::floor((ev.y - list_top + tree_scroll_y) / row_h));
                                if (idx >= 0 && static_cast<size_t>(idx) < visible_tree_rows.size()) next_row_hover = idx;
                            }
                        }
                    }
                    if (next_toggle_hover != hovered_tree_toggle || next_visibility_hover != hovered_tree_visibility ||
                        next_row_hover != hovered_tree_row) {
                        hovered_tree_toggle = next_toggle_hover;
                        hovered_tree_visibility = next_visibility_hover;
                        hovered_tree_row = next_row_hover;
                        dirty = true;
                    }
                    if (hovered_projection != in_projection) {
                        hovered_projection = in_projection;
                        dirty = true;
                    }
                    if (in_tree_panel || in_collapsed_pill || in_projection) {
                        SendCursorIfChanged((next_toggle_hover || next_visibility_hover || next_row_hover >= 0 || in_projection) ?
                            PULSE_VIEWPORT_CURSOR_HAND : PULSE_VIEWPORT_CURSOR_ARROW);
                        if (nav_hovered_face >= 0) { nav_hovered_face = -1; dirty = true; }
                    } else {
                        int cx = 0, cy = 0, csize = 0;
                        GetNavCubeRect(cx, cy, csize);
                        const NavCubeHit nh = HitTestNavCube(
                            static_cast<int>(std::lround(ev.x)), static_cast<int>(std::lround(ev.y)),
                            cx, cy, csize, camera);
                        const int next_hover = nh.hit ? nh.face : -1;
                        SendCursorIfChanged(next_hover >= 0 ? PULSE_VIEWPORT_CURSOR_HAND : PULSE_VIEWPORT_CURSOR_ARROW);
                        if (next_hover != nav_hovered_face) {
                            nav_hovered_face = next_hover;
                            dirty = true;
                        }
                    }
                }
                break;
            }
            case PULSE_VIEWPORT_POINTER_WHEEL:
                if (has_mesh && ev.wheel_delta != 0 && !in_projection) {
                    if (in_tree_panel) {
                        const float steps = static_cast<float>(ev.wheel_delta) / 120.0f;
                        tree_scroll_y -= steps * static_cast<float>(Dip(28)) * 2.5f;
                        ClampTreeScroll();
                        dirty = true;
                    } else {
                        const float factor = ev.wheel_delta > 0 ? 0.88f : 1.136f;
                        camera.distance = (std::clamp)(camera.distance * factor, model_radius * 0.2f, model_radius * 40.0f);
                        dirty = true;
                    }
                }
                break;
            case PULSE_VIEWPORT_POINTER_LEAVE:
                if (drag.button == 0) {
                    SendCursorIfChanged(PULSE_VIEWPORT_CURSOR_ARROW);
                    if (nav_hovered_face >= 0 || hovered_tree_row >= 0 || hovered_tree_toggle || hovered_tree_visibility || hovered_projection) {
                        nav_hovered_face = -1;
                        hovered_tree_row = -1;
                        hovered_tree_toggle = false;
                        hovered_tree_visibility = false;
                        hovered_projection = false;
                        dirty = true;
                    }
                }
                break;
            case PULSE_VIEWPORT_POINTER_CANCEL:
                drag = {};
                SendCursorIfChanged(PULSE_VIEWPORT_CURSOR_ARROW);
                break;
            default:
                break;
        }
        return dirty;
    }

    bool HandleKey(const VpKeyPayload& ev) {
        if (!has_mesh || ev.kind != PULSE_VIEWPORT_KEY_DOWN) return false;
        constexpr float kPi = 3.14159265f;
        const uint32_t wp = ev.vk;

        if (wp == 'X' || wp == 'Y' || wp == 'Z') {
            const ULONGLONG now = GetTickCount64();
            const wchar_t cur = static_cast<wchar_t>(wp);
            if (pending_axis_key != 0 && pending_axis_key != cur && (now - pending_axis_tick) <= 900ull) {
                const wchar_t a = (std::min)(pending_axis_key, cur);
                const wchar_t b = (std::max)(pending_axis_key, cur);
                pending_axis_key = 0;
                if (a == L'X' && b == L'Y') SwitchPlaneView(0);
                else if (a == L'X' && b == L'Z') SwitchPlaneView(1);
                else if (a == L'Y' && b == L'Z') SwitchPlaneView(2);
                return true;
            }
            pending_axis_key = cur;
            pending_axis_tick = now;
            return false;
        }
        pending_axis_key = 0;

        if (wp == VK_ESCAPE) {
            bool changed = false;
            if (selected_part_index >= 0 || selected_tree_node >= 0) {
                selected_parts.assign(d3d.parts.size(), 0);
                selected_part_index = -1;
                selected_tree_node = -1;
                changed = true;
            }
            if (explode_factor > 0.02f || (animating_explode && explode_target > 0.02f)) {
                explode_target = 0.0f;
                animating_explode = true;
                changed = true;
            }
            if (changed) {
                SyncEscapeState();
                SendFooter();
            }
            return changed;
        }
        const bool shift = (ev.modifiers & PULSE_VIEWPORT_MOD_SHIFT) != 0;
        if (wp == 'T' && shift && !ev.repeat) {
            if (!ui_tree_nodes.empty() && TreeFits()) {
                show_tree = !show_tree;
                hovered_tree_row = -1;
                hovered_tree_toggle = false;
                hovered_tree_visibility = false;
                return true;
            }
            return false;
        }
        if (wp == 'H' && !ev.repeat) {
            const bool changed = shift ? visibility.ToggleAll(d3d.parts, ui_tree_nodes)
                                       : visibility.HideSelection(selected_parts, d3d.parts, ui_tree_nodes);
            if (!changed) return false;
            SendFooter();
            return true;
        }
        if (wp == 'R') {
            animating_camera = false;
            camera.FitBounds(bounds, explode_factor);
            return true;
        }
        if (wp == '0' || wp == '7' || wp == VK_NUMPAD0 || wp == VK_NUMPAD7) { AnimateCameraTo(0.68f, 0.46f); return true; }
        if (wp == '1' || wp == VK_NUMPAD1) { AnimateCameraTo(-kPi * 0.5f, 0.0f); return true; }
        if (wp == '2' || wp == VK_NUMPAD2) { AnimateCameraTo( kPi * 0.5f, 0.0f); return true; }
        if (wp == '3' || wp == VK_NUMPAD3) { AnimateCameraTo( 0.0f,       0.0f); return true; }
        if (wp == '4' || wp == VK_NUMPAD4) { AnimateCameraTo( kPi,        0.0f); return true; }
        if (wp == '5' || wp == VK_NUMPAD5) { AnimateCameraTo(-kPi * 0.5f,  1.54f); return true; }
        if (wp == '6' || wp == VK_NUMPAD6) { AnimateCameraTo(-kPi * 0.5f, -1.54f); return true; }
        if (wp == 'W') { wireframe = !wireframe; SendFooter(); return true; }
        if (wp == 'E') { show_edges = !show_edges; return true; }
        if (wp == 'B') {
            explode_target = (explode_factor < 0.05f) ? 0.65f : 0.0f;
            animating_explode = true;
            SyncEscapeState();
            return true;
        }
        if (wp == VK_OEM_PLUS || wp == VK_ADD) {
            animating_explode = false;
            explode_factor = (std::clamp)(explode_factor + 0.1f, 0.0f, 1.0f);
            explode_target = explode_factor;
            SyncEscapeState();
            SendFooter();
            return true;
        }
        if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) {
            animating_explode = false;
            explode_factor = (std::clamp)(explode_factor - 0.1f, 0.0f, 1.0f);
            explode_target = explode_factor;
            SyncEscapeState();
            SendFooter();
            return true;
        }
        return false;
    }

    bool StepAnimations() {
        bool dirty = false;
        if (animating_camera) {
            const float dyaw = WrapAngleDiff(cam_target_yaw, camera.yaw);
            const float dpitch = cam_target_pitch - camera.pitch;
            if (std::fabs(dyaw) < 0.004f && std::fabs(dpitch) < 0.004f) {
                camera.yaw = cam_target_yaw;
                camera.pitch = cam_target_pitch;
                animating_camera = false;
            } else {
                camera.yaw += dyaw * 0.24f;
                camera.pitch += dpitch * 0.24f;
            }
            dirty = true;
        }
        if (animating_explode) {
            const float diff = explode_target - explode_factor;
            if (std::fabs(diff) < 0.008f) {
                explode_factor = explode_target;
                animating_explode = false;
                SyncEscapeState();
                SendFooter();
            } else {
                explode_factor += diff * 0.22f;
            }
            dirty = true;
        }
        return dirty;
    }
};

} // namespace

int RunDirectCompositionViewport(
    uint64_t pipe_in_handle,
    uint64_t pipe_out_handle,
    uint32_t init_width,
    uint32_t init_height,
    float init_dpi_scale,
    bool init_dark_theme,
    CadLoadFn loader) {
    HANDLE pipe_in = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(pipe_in_handle));
    HANDLE pipe_out = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(pipe_out_handle));
    if (!pipe_in || pipe_in == INVALID_HANDLE_VALUE || !pipe_out || pipe_out == INVALID_HANDLE_VALUE || !loader) {
        return 2;
    }

    DCompViewportRunner runner;
    runner.pipe_in = pipe_in;
    runner.pipe_out = pipe_out;
    runner.vp_width = (std::clamp)(init_width, 16u, 8192u);
    runner.vp_height = (std::clamp)(init_height, 16u, 8192u);
    runner.dpi_scale = (std::clamp)(init_dpi_scale, 0.5f, 4.0f);
    runner.dark_theme = init_dark_theme;

    std::string error;
    if (!CreateDevice(runner.d3d.device, runner.d3d.ctx, error) ||
        !InitPipelineStates(runner.d3d, error)) {
        runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, error);
        return 10;
    }

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactoryMedia> media_factory;
    if (FAILED(runner.d3d.device.As(&dxgi_device)) ||
        FAILED(dxgi_device->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&media_factory)))) {
        runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "DXGI media factory unavailable.");
        return 11;
    }

    if (FAILED(DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &runner.dcomp_surface)) ||
        !runner.dcomp_surface) {
        runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "DCompositionCreateSurfaceHandle failed.");
        return 12;
    }

    DXGI_SWAP_CHAIN_DESC1 sc_desc{};
    sc_desc.Width = runner.vp_width;
    sc_desc.Height = runner.vp_height;
    sc_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = 2;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    sc_desc.Scaling = DXGI_SCALING_STRETCH;
    sc_desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    if (FAILED(media_factory->CreateSwapChainForCompositionSurfaceHandle(
            runner.d3d.device.Get(), runner.dcomp_surface, &sc_desc, nullptr, &runner.swap_chain))) {
        runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "CreateSwapChainForCompositionSurfaceHandle failed.");
        return 13;
    }

    QueryBestMsaa(runner.d3d.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, runner.msaa_count, runner.msaa_quality);
    InitNavCube(runner.d3d.device.Get(), runner.nav_cube);
    runner.InitD2D();
    if (!runner.RecreateTargets(runner.vp_width, runner.vp_height) || !runner.RenderFrame(false)) {
        runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "Failed to initialize D3D11 viewport targets.");
        return 14;
    }

    VpSurfacePayload surf{
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(runner.dcomp_surface)),
        runner.vp_width, runner.vp_height
    };
    if (!runner.SendEvent(VpEvtKind::SurfaceAttached, &surf, sizeof(surf))) {
        return 15;
    }

    // Background loader thread: loads CAD files off the render thread and discards stale generations.
    std::thread load_thread([&]() {
        for (;;) {
            LoadJob job;
            {
                std::unique_lock lock(runner.load_mutex);
                runner.load_cv.wait(lock, [&]() {
                    return runner.stop_requested.load(std::memory_order_acquire) || runner.load_job.has_value();
                });
                if (runner.stop_requested.load(std::memory_order_acquire)) break;
                job = std::move(*runner.load_job);
                runner.load_job.reset();
            }
            if (job.request_id != runner.load_request_id.load(std::memory_order_acquire)) continue;

            LoadedMeshResult res{};
            res.generation = job.generation;
            res.request_id = job.request_id;
            try {
                res.status = loader(job.path, res.mesh, res.error);
            } catch (const std::exception& ex) {
                res.error = ex.what();
            }
            if (job.request_id != runner.load_request_id.load(std::memory_order_acquire)) continue;

            {
                std::lock_guard lock(runner.queue_mutex);
                runner.loaded_results.push_back(std::move(res));
            }
            runner.queue_cv.notify_one();
        }
    });

    // Background pipe reader thread: coalesces high-frequency pointer moves & resizes.
    std::thread read_thread([&]() {
        while (!runner.stop_requested.load(std::memory_order_acquire)) {
            VpPipeHeader hdr{};
            if (!ReadExactPipe(pipe_in, &hdr, sizeof(hdr))) break;
            if (hdr.magic != kVpPipeMagic || hdr.payload_bytes > kVpMaxPayloadBytes) break;

            IncomingMsg msg{};
            msg.kind = static_cast<VpMsgKind>(hdr.kind);
            if (hdr.payload_bytes > 0) {
                msg.payload.resize(hdr.payload_bytes);
                if (!ReadExactPipe(pipe_in, msg.payload.data(), hdr.payload_bytes)) break;
            }

            if (msg.kind == VpMsgKind::Shutdown) break;

            {
                std::lock_guard lock(runner.queue_mutex);
                bool coalesced = false;
                if (!runner.inbox.empty()) {
                    auto& back = runner.inbox.back();
                    if (msg.kind == VpMsgKind::Resize && back.kind == VpMsgKind::Resize) {
                        back.payload = std::move(msg.payload);
                        coalesced = true;
                    } else if (msg.kind == VpMsgKind::Pointer && back.kind == VpMsgKind::Pointer &&
                               msg.payload.size() >= sizeof(VpPointerPayload) &&
                               back.payload.size() >= sizeof(VpPointerPayload)) {
                        VpPointerPayload cur_p{}, back_p{};
                        std::memcpy(&cur_p, msg.payload.data(), sizeof(cur_p));
                        std::memcpy(&back_p, back.payload.data(), sizeof(back_p));
                        if (cur_p.kind == PULSE_VIEWPORT_POINTER_MOVE && back_p.kind == PULSE_VIEWPORT_POINTER_MOVE) {
                            back.payload = std::move(msg.payload);
                            coalesced = true;
                        }
                    }
                }
                if (!coalesced) {
                    runner.inbox.push_back(std::move(msg));
                }
            }
            runner.queue_cv.notify_one();
        }
        runner.RequestStop();
    });

    // Main render loop.
    while (!runner.stop_requested.load(std::memory_order_acquire)) {
        std::deque<IncomingMsg> batch;
        std::deque<LoadedMeshResult> meshes;
        {
            std::unique_lock lock(runner.queue_mutex);
            const bool animating = runner.visible && (runner.animating_camera || runner.animating_explode);
            if (runner.inbox.empty() && runner.loaded_results.empty() && !runner.stop_requested.load(std::memory_order_acquire)) {
                if (animating) {
                    runner.queue_cv.wait_for(lock, std::chrono::milliseconds(16), [&]() {
                        return runner.stop_requested.load(std::memory_order_acquire) ||
                               !runner.inbox.empty() || !runner.loaded_results.empty();
                    });
                } else {
                    runner.queue_cv.wait(lock, [&]() {
                        return runner.stop_requested.load(std::memory_order_acquire) ||
                               !runner.inbox.empty() || !runner.loaded_results.empty();
                    });
                }
            }
            if (runner.stop_requested.load(std::memory_order_acquire)) break;
            batch.swap(runner.inbox);
            meshes.swap(runner.loaded_results);
        }

        bool dirty = false;
        bool immediate_present = false;

        for (auto& msg : batch) {
            switch (msg.kind) {
                case VpMsgKind::LoadFile: {
                    if (msg.payload.size() < sizeof(VpLoadFileHeader)) break;
                    VpLoadFileHeader hdr{};
                    std::memcpy(&hdr, msg.payload.data(), sizeof(hdr));
                    if (msg.payload.size() < sizeof(hdr) + hdr.path_utf8_bytes) break;
                    std::string utf8(reinterpret_cast<const char*>(msg.payload.data() + sizeof(hdr)), hdr.path_utf8_bytes);
                    runner.active_generation = hdr.generation;
                    const uint64_t request_id = ++runner.load_request_id;
                    runner.ClearScene();
                    runner.SendStatus(hdr.generation, PULSE_VIEWPORT_LOADING, "正在加载 3D 模型...");
                    {
                        std::lock_guard lock(runner.load_mutex);
                        runner.load_job = LoadJob{hdr.generation, request_id, Utf8ToWideStr(utf8)};
                    }
                    runner.load_cv.notify_one();
                    dirty = true;
                    break;
                }
                case VpMsgKind::CancelLoad: {
                    if (msg.payload.size() < sizeof(VpCancelLoadPayload)) break;
                    VpCancelLoadPayload p{};
                    std::memcpy(&p, msg.payload.data(), sizeof(p));
                    if (runner.active_generation != p.generation) break;
                    runner.active_generation.reset();
                    ++runner.load_request_id;
                    {
                        std::lock_guard lock(runner.load_mutex);
                        runner.load_job.reset();
                    }
                    runner.ClearScene();
                    dirty = true;
                    break;
                }
                case VpMsgKind::Resize: {
                    if (msg.payload.size() < sizeof(VpResizePayload)) break;
                    VpResizePayload p{};
                    std::memcpy(&p, msg.payload.data(), sizeof(p));
                    const float next_dpi = (std::clamp)(p.dpi_scale, 0.5f, 4.0f);
                    if (std::fabs(next_dpi - runner.dpi_scale) > 0.01f) {
                        runner.dpi_scale = next_dpi;
                        runner.RecreateTextFormats();
                    }
                    const uint32_t nw = (std::clamp)(p.width, 16u, 8192u);
                    const uint32_t nh = (std::clamp)(p.height, 16u, 8192u);
                    if (nw != runner.vp_width || nh != runner.vp_height) {
                        if (!runner.RecreateTargets(nw, nh)) {
                            runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "Failed to resize D3D11 viewport targets.");
                            runner.RequestStop();
                            break;
                        }
                        runner.ClampTreeScroll();
                    }
                    dirty = true;
                    immediate_present = true;
                    break;
                }
                case VpMsgKind::SetTheme: {
                    if (msg.payload.size() < sizeof(VpBoolPayload)) break;
                    VpBoolPayload p{};
                    std::memcpy(&p, msg.payload.data(), sizeof(p));
                    const bool next_dark = p.value != 0;
                    if (next_dark != runner.dark_theme) {
                        runner.dark_theme = next_dark;
                        dirty = true;
                    }
                    break;
                }
                case VpMsgKind::SetVisible: {
                    if (msg.payload.size() < sizeof(VpBoolPayload)) break;
                    VpBoolPayload p{};
                    std::memcpy(&p, msg.payload.data(), sizeof(p));
                    runner.visible = p.value != 0;
                    if (runner.visible && runner.has_mesh) {
                        dirty = true;
                        immediate_present = true;
                    }
                    break;
                }
                case VpMsgKind::Pointer: {
                    if (msg.payload.size() < sizeof(VpPointerPayload)) break;
                    VpPointerPayload p{};
                    std::memcpy(&p, msg.payload.data(), sizeof(p));
                    if (runner.HandlePointer(p)) dirty = true;
                    break;
                }
                case VpMsgKind::Key: {
                    if (msg.payload.size() < sizeof(VpKeyPayload)) break;
                    VpKeyPayload p{};
                    std::memcpy(&p, msg.payload.data(), sizeof(p));
                    if (runner.HandleKey(p)) dirty = true;
                    break;
                }
                default:
                    break;
            }
            if (runner.stop_requested.load(std::memory_order_acquire)) break;
        }
        if (runner.stop_requested.load(std::memory_order_acquire)) break;

        for (auto& loaded : meshes) {
            if (loaded.request_id != runner.load_request_id.load(std::memory_order_acquire)) continue;
            if (loaded.status != WorkerStatus::Ok) {
                runner.has_mesh = false;
                runner.selected_parts.clear();
                runner.selected_part_index = -1;
                runner.SyncEscapeState();
                runner.SendStatus(loaded.generation, PULSE_VIEWPORT_FAILED,
                    loaded.error.empty() ? "无法解析该 3D 模型文件" : loaded.error);
                continue;
            }
            std::string upload_err;
            if (!UploadMeshGeometry(runner.d3d, loaded.mesh, upload_err)) {
                runner.has_mesh = false;
                runner.SendStatus(loaded.generation, PULSE_VIEWPORT_FAILED, upload_err);
                continue;
            }
            runner.has_mesh = true;
            runner.mesh_format = loaded.mesh.format;
            runner.mesh_triangles = loaded.mesh.TriangleCount();
            runner.bounds = loaded.mesh.bounds;
            runner.model_radius = (std::max)(loaded.mesh.bounds.Radius(), 1e-3f);
            runner.wireframe = false;
            runner.show_edges = true;
            runner.ortho_mode = true;
            runner.hovered_projection = false;
            runner.explode_factor = 0.0f;
            runner.explode_target = 0.0f;
            runner.animating_explode = false;
            runner.animating_camera = false;
            runner.nav_hovered_face = -1;
            runner.visibility = {};
            runner.selected_parts.assign(runner.d3d.parts.size(), 0);
            runner.selected_part_index = -1;
            runner.BuildUiTreeFromMesh();
            runner.camera.FitBounds(runner.bounds, 0.0f);
            runner.SyncEscapeState();
            if (!runner.RenderFrame(false)) {
                runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "Failed to present the 3D viewport.");
                runner.RequestStop();
                break;
            }
            runner.SendStatus(loaded.generation, PULSE_VIEWPORT_READY, "");
            runner.SendFooter();
            dirty = false;
        }

        if (runner.visible && runner.StepAnimations()) {
            dirty = true;
        }

        if (dirty && runner.visible) {
            if (!runner.RenderFrame(!immediate_present)) {
                runner.SendStatus(std::nullopt, PULSE_VIEWPORT_FAILED, "Failed to present the 3D viewport.");
                break;
            }
        }
    }

    runner.RequestStop();
    if (load_thread.joinable()) load_thread.join();
    if (read_thread.joinable()) {
        CancelSynchronousIo(read_thread.native_handle());
        read_thread.join();
    }
    return 0;
}

} // namespace pulse_cad
