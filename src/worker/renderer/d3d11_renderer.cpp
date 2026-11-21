#define NOMINMAX
#include "worker/renderer/d3d11_renderer.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <DirectXMath.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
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
    float3 topColor = float3(0.94, 0.96, 0.985);
    float3 botColor = float3(0.83, 0.87, 0.925);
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
    float3 base = i.color.rgb;

    if (highlightParams.x > 0.5) {
        // Warm CAD selection highlight (amber-orange)
        float3 selTint = float3(1.0, 0.60, 0.18);
        base = lerp(base, selTint, 0.68);
        rim *= 2.4;
        spec *= 1.35;
    } else if (highlightParams.x < -0.1) {
        // Subtle context dim on unselected parts when a selection is active
        float gray = dot(base, float3(0.299, 0.587, 0.114));
        base = lerp(base, float3(gray, gray, gray), 0.32) * 0.88;
    }

    float3 lit = base * (ambient + diffuse) + float3(spec + rim, spec + rim * 0.95, spec + rim * 0.85);
    return float4(saturate(lit), 1.0);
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

    CameraFrame BuildFrame(float aspect, float model_radius, float explode_factor) const noexcept {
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
        const float near_plane = (std::max)(distance - effective_radius * 2.0f, distance * 0.12f);
        const float far_plane = distance + effective_radius * 3.0f + 1.0f;

        const XMMATRIX view = XMMatrixLookAtRH(eye, tgt, up);
        const XMMATRIX proj = XMMatrixPerspectiveFovRH(XMConvertToRadians(38.0f), (std::max)(aspect, 0.1f), near_plane, far_plane);

        const XMVECTOR view_dir = XMVector3Normalize(XMVectorSubtract(eye, tgt));
        const XMVECTOR right_dir = XMVector3Normalize(XMVector3Cross(up, view_dir));
        const XMVECTOR cam_up = XMVector3Normalize(XMVector3Cross(right_dir, view_dir));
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

bool InitPipelineAndGeometry(D3DResources& r, const CadMesh& mesh, std::string& error) {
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

    D3D11_RASTERIZER_DESC rs_desc{};
    rs_desc.FillMode = D3D11_FILL_SOLID;
    rs_desc.CullMode = D3D11_CULL_NONE;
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
    const std::vector<uint8_t>* selected_parts) {
    using namespace DirectX;
    const float clear_color[4] = {0.88f, 0.91f, 0.95f, 1.0f};
    r.ctx->ClearRenderTargetView(rtv, clear_color);
    r.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    r.ctx->RSSetViewports(1, &vp);
    r.ctx->OMSetRenderTargets(1, &rtv, dsv);

    // 1. Studio gradient background
    r.ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    r.ctx->OMSetDepthStencilState(r.ds_disabled.Get(), 0);
    r.ctx->RSSetState(r.rs_solid.Get());
    r.ctx->IASetInputLayout(nullptr);
    r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.ctx->VSSetShader(r.bg_vs.Get(), nullptr, 0);
    r.ctx->PSSetShader(r.bg_ps.Get(), nullptr, 0);
    r.ctx->Draw(3, 0);

    const float clamped_explode = (std::clamp)(explode_factor, 0.0f, 1.0f);
    const CameraFrame frame = camera.BuildFrame(static_cast<float>(width) / static_cast<float>(height), model_radius, clamped_explode);
    ID3D11Buffer* cbs[] = {r.scene_cb.Get()};
    r.ctx->VSSetConstantBuffers(0, 1, cbs);
    r.ctx->PSSetConstantBuffers(0, 1, cbs);
    r.ctx->OMSetDepthStencilState(r.ds_enabled.Get(), 0);

    bool any_selected = false;
    if (selected_parts && selected_parts->size() == r.parts.size()) {
        for (uint8_t flag : *selected_parts) {
            if (flag) { any_selected = true; break; }
        }
    }

    const bool exploded = clamped_explode > 1e-4f && r.parts.size() > 1u;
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

    if (!exploded && !any_selected) {
        UploadPartConstants(r, frame, XMMatrixIdentity(), 0.0f, {0, 0, 0, 0});
        r.ctx->DrawIndexed(r.total_indices, 0, 0);
    } else {
        for (size_t i = 0; i < r.parts.size(); ++i) {
            const auto& part = r.parts[i];
            if (part.index_count == 0) continue;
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

        if (!exploded && !any_selected) {
            UploadPartConstants(r, frame, XMMatrixIdentity(), 0.0f, {0.14f, 0.18f, 0.24f, 0.74f});
            r.ctx->Draw(r.total_edge_vertices, 0);
        } else {
            for (size_t i = 0; i < r.parts.size(); ++i) {
                const auto& part = r.parts[i];
                if (part.edge_count < 2u) continue;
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
    std::vector<HTREEITEM> node_to_item;
    bool updating_tree_from_3d = false;

    bool dragging_orbit = false;
    bool dragging_pan = false;
    POINT down_mouse{0, 0};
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
            case kBtnExplode: return explode_factor > 0.02f || (animating_explode && explode_target > 0.02f);
            default:          return false;
        }
    }

    void InvalidateToolbarButtons() {
        for (int id : {kBtnTree, kBtnReset, kBtnIso, kBtnFront, kBtnTop, kBtnRight, kBtnWire, kBtnEdges, kBtnExplode}) {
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
        const CameraFrame frame = camera.BuildFrame(static_cast<float>(vp_width) / static_cast<float>(vp_height), model_radius, clamped_explode);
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
            if (part.index_count == 0) continue;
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
            camera, model_radius, wireframe, show_edges, explode_factor, &selected_parts);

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

        if (tree_header_hwnd) {
            ShowWindow(tree_header_hwnd, show_tree ? SW_SHOW : SW_HIDE);
            if (show_tree) {
                MoveWindow(tree_header_hwnd, 0, content_y, left_w - 1, hdr_h, TRUE);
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
            std::wstring label = Utf8ToWideStr(node.name);
            if (label.empty()) label = L"Node " + std::to_wstring(i + 1);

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
        } else if (wp == 'T') {
            show_tree = !show_tree;
            RECT rc{};
            GetClientRect(main_hwnd, &rc);
            LayoutChildren(rc.right - rc.left, rc.bottom - rc.top);
            InvalidateToolbarButtons();
            InvalidateRect(main_hwnd, nullptr, TRUE);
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
            state->camera.FitBounds(state->bounds, state->explode_factor);
            state->RenderNow();
            return 0;
        case WM_LBUTTONDOWN:
            SetFocus(hwnd);
            SetCapture(hwnd);
            state->down_mouse = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            state->last_mouse = state->down_mouse;
            state->total_drag_px = 0;
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                state->dragging_pan = true;
            } else {
                state->dragging_orbit = true;
            }
            return 0;
        case WM_LBUTTONUP: {
            const bool was_click = state->dragging_orbit && state->total_drag_px <= 4;
            const POINT up_pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            state->dragging_orbit = false;
            state->dragging_pan = false;
            ReleaseCapture();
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
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
            SetFocus(hwnd);
            SetCapture(hwnd);
            state->dragging_pan = true;
            state->last_mouse = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            return 0;
        case WM_RBUTTONUP:
        case WM_MBUTTONUP:
            state->dragging_pan = false;
            if (!state->dragging_orbit) ReleaseCapture();
            return 0;
        case WM_MOUSEMOVE: {
            const POINT cur{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            const int idx = cur.x - state->last_mouse.x;
            const int idy = cur.y - state->last_mouse.y;
            state->total_drag_px += std::abs(idx) + std::abs(idy);
            const float dx = static_cast<float>(idx);
            const float dy = static_cast<float>(idy);
            state->last_mouse = cur;
            if (state->dragging_orbit) {
                if (state->animating_camera) {
                    state->animating_camera = false;
                    KillTimer(state->main_hwnd, kCamTimerId);
                }
                state->camera.yaw -= dx * 0.008f;
                state->camera.pitch = (std::clamp)(state->camera.pitch + dy * 0.008f, -1.54f, 1.54f);
                state->RenderNow();
            } else if (state->dragging_pan) {
                using namespace DirectX;
                const float cp = std::cos(state->camera.pitch);
                const float sp = std::sin(state->camera.pitch);
                const float cy = std::cos(state->camera.yaw);
                const float sy = std::sin(state->camera.yaw);
                const XMVECTOR view_dir = XMVector3Normalize(XMVectorSet(cp * cy, cp * sy, sp, 0.0f));
                const XMVECTOR up = XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f);
                const XMVECTOR right_dir = XMVector3Normalize(XMVector3Cross(up, view_dir));
                const XMVECTOR cam_up = XMVector3Normalize(XMVector3Cross(right_dir, view_dir));
                const float scale = state->camera.distance * 0.0014f;
                XMVECTOR tgt = XMLoadFloat3(&state->camera.target);
                tgt = XMVectorAdd(tgt, XMVectorScale(right_dir, -dx * scale));
                tgt = XMVectorAdd(tgt, XMVectorScale(cam_up, dy * scale));
                XMStoreFloat3(&state->camera.target, tgt);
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
                case kBtnTree:    state->HandleKey('T'); break;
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
    DrawFrame(r, rtv.Get(), dsv.Get(), width, height, camera, mesh.bounds.Radius(), false, true, explode_factor, nullptr);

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
    make_btn(L"装配树 (T)", kBtnTree, x, 86); x += 96;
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
    state.tree_header_hwnd = CreateWindowExW(0, L"STATIC", L"   装配体结构树 (点击高亮)",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
        0, state.toolbar_h + 1, state.sidebar_w - 1, state.Dip(32),
        state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kTreeHeader)), hinst, nullptr);
    SendMessageW(state.tree_header_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font_bold), TRUE);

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
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

} // namespace pulse_cad
