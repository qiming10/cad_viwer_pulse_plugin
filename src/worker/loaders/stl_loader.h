#pragma once

#include "common/cad_mesh.h"

#include <filesystem>
#include <string>

namespace pulse_cad {

bool LoadStlFile(const std::filesystem::path& path, CadMesh& out_mesh, std::string& error);

} // namespace pulse_cad
