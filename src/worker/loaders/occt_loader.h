#pragma once

#include "common/cad_mesh.h"
#include "common/ipc_protocol.h"

#include <filesystem>
#include <string>

namespace pulse_cad {

enum class OcctFormat {
    Step,
    Iges,
    Brep,
};

bool HasOcctSupport() noexcept;

WorkerStatus LoadOcctFile(const std::filesystem::path& path, OcctFormat format, CadMesh& out_mesh, std::string& error);

bool GenerateOcctTestFixtures(const std::filesystem::path& output_dir, std::string& error);

} // namespace pulse_cad
