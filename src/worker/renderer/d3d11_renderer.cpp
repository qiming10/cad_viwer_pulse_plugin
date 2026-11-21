#define NOMINMAX
#include "worker/renderer/d3d11_renderer.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <DirectXMath.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace pulse_cad {
namespace {

using DirectX::XMFLOAT3;
using DirectX::XMFLOAT4;
using DirectX::XMFLOAT4X4;
using DirectX::XMMATRIX;
using DirectX::XMVECTOR;
using Microsoft::WRL::ComPtr;

constexpr int kToolbarHeight = 44;
constexpr UINT_PTR kAnimTimerId = 1;

enum ControlId : int {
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
};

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
    float3 topColor = float3(0.92, 0.94, 0.97);
    float3 botColor = float3(0.80, 0.84, 0.90);
    float3 bg = lerp(topColor, botColor, saturate(i.uv.y));
    float2 d = i.uv - float2(0.5, 0.45);
    float vignette = saturate(1.0 - dot(d, d) * 0.42);
    bg *= lerp(0.92, 1.02, vignette);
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
    float rim = pow(1.0 - saturate(dot(n, v)), 3.0) * 0.14;

    float3 ambient = lerp(float3(0.24, 0.27, 0.31), float3(0.42, 0.46, 0.52), hemi);
    float3 diffuse = float3(0.76, 0.77, 0.79) * ndlKey + float3(0.30, 0.34, 0.40) * ndlFill;
    float3 base = i.color.rgb;
    float3 lit = base * (ambient + diffuse) + float3(spec + rim, spec + rim, spec + rim * 1.1);
    lit = saturate(lit);
    return float4(lit, 1.0);
}
)";

constexpr const char* kEdgeShaderSrc = R"(
cbuffer SceneCB : register(b0) {
    float4x4 mvp;
    float4x4 world;
    float4 cameraPos;
    float4 lightKeyDir;
    float4 lightFillDir;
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
    o.pos.z -= 0.000015 * o.pos.w;
    o.color = v.color;
    return o;
}

float4 PSMain(VSOut i) : SV_TARGET {
    return float4(i.color.rgb, 1.0);
}
)";

struct alignas(16) SceneConstants {
    XMFLOAT4X4 mvp;
    XMFLOAT4X4 world;
    XMFLOAT4 camera_pos;
    XMFLOAT4 light_key_dir;
    XMFLOAT4 light_fill_dir;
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
    ComPtr<ID3D11DepthStencilState> ds_enabled;
    ComPtr<ID3D11DepthStencilState> ds_disabled;

    std::vector<CadPart> parts;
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
        if (SUCCEEDED(hr)) {
            return true;
        }
    }
    error = "Failed to create D3D11 device (both Hardware and WARP failed).";
    return false;
}

bool InitPipelineAndGeometry(D3DResources& r, const CadMesh& mesh, std::string& error) {
    ComPtr<ID3DBlob> vs_blob, ps_blob;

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
        !CompileShader(kMeshShaderSrc, "PSMain", "ps_4_0", ps_blob, error)) {
        return false;
    }
    if (FAILED(r.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &r.mesh_vs)) ||
        FAILED(r.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &r.mesh_ps))) {
        error = "Failed to create mesh shaders.";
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
    if (r.parts.empty()) {
        CadPart whole{};
        whole.index_start = 0;
        whole.index_count = r.total_indices;
        whole.edge_start = 0;
        whole.edge_count = r.total_edge_vertices;
        whole.bounds = mesh.bounds;
        r.parts.push_back(whole);
    }

    D3D11_RASTERIZER_DESC rs_desc{};
    rs_desc.FillMode = D3D11_FILL_SOLID;
    rs_desc.CullMode = D3D11_CULL_NONE;
    rs_desc.DepthClipEnable = TRUE;
    rs_desc.MultisampleEnable = TRUE;
    rs_desc.AntialiasedLineEnable = TRUE;
    rs_desc.SlopeScaledDepthBias = 1.0f;
    rs_desc.DepthBias = 1;
    if (FAILED(r.device->CreateRasterizerState(&rs_desc, &r.rs_solid))) {
        error = "Failed to create solid rasterizer state.";
        return false;
    }

    rs_desc.FillMode = D3D11_FILL_WIREFRAME;
    rs_desc.SlopeScaledDepthBias = 0.0f;
    rs_desc.DepthBias = 0;
    if (FAILED(r.device->CreateRasterizerState(&rs_desc, &r.rs_wire))) {
        error = "Failed to create wireframe rasterizer state.";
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

void UploadPartConstants(D3DResources& r, const CameraFrame& frame, const XMMATRIX& world) {
    using namespace DirectX;
    SceneConstants cb{};
    XMStoreFloat4x4(&cb.mvp, XMMatrixTranspose(world * frame.view_proj));
    XMStoreFloat4x4(&cb.world, XMMatrixTranspose(world));
    cb.camera_pos = frame.camera_pos;
    cb.light_key_dir = frame.light_key_dir;
    cb.light_fill_dir = frame.light_fill_dir;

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
    float explode_factor) {
    using namespace DirectX;
    const float clear_color[4] = {0.86f, 0.89f, 0.94f, 1.0f};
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

    if (!exploded) {
        UploadPartConstants(r, frame, XMMatrixIdentity());
        r.ctx->DrawIndexed(r.total_indices, 0, 0);
    } else {
        for (const auto& part : r.parts) {
            if (part.index_count == 0) continue;
            const float d = explode_scale * part.explode_weight;
            const XMMATRIX world = XMMatrixTranslation(part.explode_dir.x * d, part.explode_dir.y * d, part.explode_dir.z * d);
            UploadPartConstants(r, frame, world);
            r.ctx->DrawIndexed(part.index_count, part.index_start, 0);
        }
    }

    // 3. Topological CAD edge overlay
    if (!wireframe && show_edges && r.edge_vb && r.total_edge_vertices >= 2u) {
        r.ctx->RSSetState(r.rs_solid.Get());
        r.ctx->IASetInputLayout(r.edge_layout.Get());
        const UINT edge_stride = sizeof(EdgeVertex);
        const UINT edge_offset = 0;
        ID3D11Buffer* evb = r.edge_vb.Get();
        r.ctx->IASetVertexBuffers(0, 1, &evb, &edge_stride, &edge_offset);
        r.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
        r.ctx->VSSetShader(r.edge_vs.Get(), nullptr, 0);
        r.ctx->PSSetShader(r.edge_ps.Get(), nullptr, 0);

        if (!exploded) {
            UploadPartConstants(r, frame, XMMatrixIdentity());
            r.ctx->Draw(r.total_edge_vertices, 0);
        } else {
            for (const auto& part : r.parts) {
                if (part.edge_count < 2u) continue;
                const float d = explode_scale * part.explode_weight;
                const XMMATRIX world = XMMatrixTranslation(part.explode_dir.x * d, part.explode_dir.y * d, part.explode_dir.z * d);
                UploadPartConstants(r, frame, world);
                r.ctx->Draw(part.edge_count, part.edge_start);
            }
        }
    }
}

struct ViewerState {
    D3DResources d3d;
    ComPtr<IDXGISwapChain> swap_chain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    HWND main_hwnd = nullptr;
    HWND viewport_hwnd = nullptr;
    HWND slider_hwnd = nullptr;
    HWND label_hwnd = nullptr;
    HFONT ui_font = nullptr;
    HBRUSH toolbar_brush = nullptr;

    OrbitCamera camera;
    BoundingBox bounds;
    float model_radius = 1.0f;
    uint32_t vp_width = 1140;
    uint32_t vp_height = 720;

    bool wireframe = false;
    bool show_edges = true;
    float explode_factor = 0.0f;
    float explode_target = 0.0f;
    bool animating_explode = false;

    bool dragging_orbit = false;
    bool dragging_pan = false;
    POINT last_mouse{0, 0};

    void UpdateExplodeUi() {
        const int pct = static_cast<int>(std::lround(explode_factor * 100.0f));
        if (slider_hwnd) {
            SendMessageW(slider_hwnd, TBM_SETPOS, TRUE, pct);
        }
        if (label_hwnd) {
            const std::wstring text = L"爆炸: " + std::to_wstring(pct) + L"% (" +
                std::to_wstring(d3d.parts.size()) + L" 部件)";
            SetWindowTextW(label_hwnd, text.c_str());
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
    }

    bool RecreateTargets(uint32_t w, uint32_t h) {
        if (w == 0 || h == 0 || !swap_chain) return false;
        vp_width = w;
        vp_height = h;
        rtv.Reset();
        dsv.Reset();
        d3d.ctx->OMSetRenderTargets(0, nullptr, nullptr);
        if (FAILED(swap_chain->ResizeBuffers(0, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0))) {
            return false;
        }
        ComPtr<ID3D11Texture2D> backbuffer;
        if (FAILED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;
        if (FAILED(d3d.device->CreateRenderTargetView(backbuffer.Get(), nullptr, &rtv))) return false;

        D3D11_TEXTURE2D_DESC depth_desc{};
        depth_desc.Width = w;
        depth_desc.Height = h;
        depth_desc.MipLevels = 1;
        depth_desc.ArraySize = 1;
        depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count = 1;
        depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ComPtr<ID3D11Texture2D> depth_tex;
        if (FAILED(d3d.device->CreateTexture2D(&depth_desc, nullptr, &depth_tex))) return false;
        return SUCCEEDED(d3d.device->CreateDepthStencilView(depth_tex.Get(), nullptr, &dsv));
    }

    void RenderNow() {
        if (!rtv || !dsv || !swap_chain) return;
        DrawFrame(d3d, rtv.Get(), dsv.Get(), vp_width, vp_height, camera, model_radius, wireframe, show_edges, explode_factor);
        swap_chain->Present(1, 0);
    }

    void HandleKey(WPARAM wp) {
        if (wp == VK_ESCAPE) {
            PostMessageW(main_hwnd, WM_CLOSE, 0, 0);
        } else if (wp == 'R') {
            camera.FitBounds(bounds, explode_factor);
            RenderNow();
        } else if (wp == '1') {
            camera.yaw = 0.68f; camera.pitch = 0.46f;
            RenderNow();
        } else if (wp == '2') {
            camera.yaw = -1.5707963f; camera.pitch = 0.0f; // Front (-Y looking +Y)
            RenderNow();
        } else if (wp == '3') {
            camera.yaw = -1.5707963f; camera.pitch = 1.54f; // Top (+Z)
            RenderNow();
        } else if (wp == '4') {
            camera.yaw = 0.0f; camera.pitch = 0.0f; // Right (+X)
            RenderNow();
        } else if (wp == 'W') {
            wireframe = !wireframe;
            RenderNow();
        } else if (wp == 'E') {
            show_edges = !show_edges;
            RenderNow();
        } else if (wp == 'X') {
            ToggleExplodeAnimated();
        } else if (wp == VK_OEM_PLUS || wp == VK_ADD) {
            SetExplodeImmediate(explode_factor + 0.1f);
        } else if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) {
            SetExplodeImmediate(explode_factor - 0.1f);
        }
    }
};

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
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                state->dragging_pan = true;
            } else {
                state->dragging_orbit = true;
            }
            state->last_mouse = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            return 0;
        case WM_LBUTTONUP:
            state->dragging_orbit = false;
            state->dragging_pan = false;
            ReleaseCapture();
            return 0;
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
            const float dx = static_cast<float>(cur.x - state->last_mouse.x);
            const float dy = static_cast<float>(cur.y - state->last_mouse.y);
            state->last_mouse = cur;
            if (state->dragging_orbit) {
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
            }
            return 0;
        }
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
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetBkColor(hdc, RGB(243, 245, 249));
            SetTextColor(hdc, RGB(30, 38, 50));
            return reinterpret_cast<LRESULT>(state->toolbar_brush);
        }
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED && state->viewport_hwnd) {
                const int w = LOWORD(lp);
                const int h = (std::max)(1, static_cast<int>(HIWORD(lp)) - kToolbarHeight);
                MoveWindow(state->viewport_hwnd, 0, kToolbarHeight, w, h, TRUE);
                state->RecreateTargets(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
                state->RenderNow();
            }
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            switch (id) {
                case kBtnReset:
                    state->SetExplodeImmediate(0.0f);
                    state->camera.FitBounds(state->bounds, 0.0f);
                    state->RenderNow();
                    break;
                case kBtnIso:   state->HandleKey('1'); break;
                case kBtnFront: state->HandleKey('2'); break;
                case kBtnTop:   state->HandleKey('3'); break;
                case kBtnRight: state->HandleKey('4'); break;
                case kBtnWire:  state->HandleKey('W'); break;
                case kBtnEdges: state->HandleKey('E'); break;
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
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (state->viewport_hwnd) {
                return SendMessageW(state->viewport_hwnd, msg, wp, lp);
            }
            return 0;
        case WM_KEYDOWN:
            state->HandleKey(wp);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kAnimTimerId);
            if (state->ui_font) { DeleteObject(state->ui_font); state->ui_font = nullptr; }
            if (state->toolbar_brush) { DeleteObject(state->toolbar_brush); state->toolbar_brush = nullptr; }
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

    UINT msaa_quality = 0;
    UINT sample_count = 4;
    if (FAILED(r.device->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, sample_count, &msaa_quality)) || msaa_quality == 0) {
        sample_count = 1;
        msaa_quality = 0;
    } else {
        msaa_quality -= 1;
    }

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
    DrawFrame(r, rtv.Get(), dsv.Get(), width, height, camera, mesh.bounds.Radius(), false, true, explode_factor);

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

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    ViewerState state;
    state.bounds = mesh.bounds;
    state.model_radius = mesh.bounds.Radius();
    state.camera.FitBounds(mesh.bounds);
    state.toolbar_brush = CreateSolidBrush(RGB(243, 245, 249));
    state.ui_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    const HINSTANCE hinst = GetModuleHandleW(nullptr);
    constexpr const wchar_t* kMainClass = L"PulseCadViewerMainWindow";
    constexpr const wchar_t* kViewportClass = L"PulseCadViewerViewport";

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

    RECT rc{0, 0, static_cast<LONG>(state.vp_width), static_cast<LONG>(state.vp_height + kToolbarHeight)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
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

    auto make_btn = [&](const wchar_t* text, int id, int x, int w) {
        HWND b = CreateWindowExW(0, L"BUTTON", text,
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            x, 8, w, 28, state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hinst, nullptr);
        SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font), TRUE);
    };

    int x = 10;
    make_btn(L"复位 (R)", kBtnReset, x, 74); x += 80;
    make_btn(L"等轴测", kBtnIso, x, 64); x += 70;
    make_btn(L"正视", kBtnFront, x, 54); x += 60;
    make_btn(L"俯视", kBtnTop, x, 54); x += 60;
    make_btn(L"右视", kBtnRight, x, 54); x += 66;
    make_btn(L"线框 (W)", kBtnWire, x, 74); x += 80;
    make_btn(L"边线 (E)", kBtnEdges, x, 74); x += 86;
    make_btn(L"爆炸视图 (X)", kBtnExplode, x, 98); x += 106;

    state.slider_hwnd = CreateWindowExW(0, TRACKBAR_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_AUTOTICKS,
        x, 9, 170, 26, state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSliderExplode)), hinst, nullptr);
    SendMessageW(state.slider_hwnd, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
    SendMessageW(state.slider_hwnd, TBM_SETTICFREQ, 10, 0);
    x += 178;

    state.label_hwnd = CreateWindowExW(0, L"STATIC", L"爆炸: 0%",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_CENTERIMAGE,
        x, 8, 170, 28, state.main_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kLabelExplode)), hinst, nullptr);
    SendMessageW(state.label_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(state.ui_font), TRUE);

    state.viewport_hwnd = CreateWindowExW(
        0, kViewportClass, L"",
        WS_CHILD | WS_VISIBLE,
        0, kToolbarHeight, static_cast<int>(state.vp_width), static_cast<int>(state.vp_height),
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

    if (!InitPipelineAndGeometry(state.d3d, mesh, error) || !state.RecreateTargets(state.vp_width, state.vp_height)) {
        DestroyWindow(state.main_hwnd);
        return false;
    }

    state.UpdateExplodeUi();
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
