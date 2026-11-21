#pragma once

#include "common/cad_mesh.h"

#include <cstdint>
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

} // namespace pulse_cad
