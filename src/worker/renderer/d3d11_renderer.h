#pragma once

#include "common/cad_mesh.h"
#include "common/ipc_protocol.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace pulse_cad {

bool RenderOffscreenBgra(
    const CadMesh& mesh,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& out_bgra,
    std::string& error,
    float explode_factor = 0.0f);

bool RunInteractiveViewer(
    const CadMesh& mesh,
    const std::wstring& window_title,
    std::string& error);

using CadLoadFn = std::function<WorkerStatus(const std::filesystem::path&, CadMesh&, std::string&)>;

// Runs a resident isolated DirectComposition 3D viewport driven by host pipe messages.
int RunDirectCompositionViewport(
    uint64_t pipe_in_handle,
    uint64_t pipe_out_handle,
    uint32_t init_width,
    uint32_t init_height,
    float init_dpi_scale,
    bool init_dark_theme,
    CadLoadFn loader);

} // namespace pulse_cad
