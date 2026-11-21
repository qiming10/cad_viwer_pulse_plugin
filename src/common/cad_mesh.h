#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace pulse_cad {

struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct Color4 {
    float r = 0.68f;
    float g = 0.74f;
    float b = 0.80f;
    float a = 1.0f;
};

struct CadVertex {
    float px, py, pz;
    float nx, ny, nz;
    float r, g, b, a;
};

struct EdgeVertex {
    float px, py, pz;
    float r, g, b, a;
};

struct BoundingBox {
    Vec3 min_pt{
        (std::numeric_limits<float>::max)(),
        (std::numeric_limits<float>::max)(),
        (std::numeric_limits<float>::max)(),
    };
    Vec3 max_pt{
        std::numeric_limits<float>::lowest(),
        std::numeric_limits<float>::lowest(),
        std::numeric_limits<float>::lowest(),
    };
    bool valid = false;

    void Expand(float x, float y, float z) noexcept {
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
            return;
        }
        if (!valid) {
            min_pt = {x, y, z};
            max_pt = {x, y, z};
            valid = true;
            return;
        }
        min_pt.x = (std::min)(min_pt.x, x);
        min_pt.y = (std::min)(min_pt.y, y);
        min_pt.z = (std::min)(min_pt.z, z);
        max_pt.x = (std::max)(max_pt.x, x);
        max_pt.y = (std::max)(max_pt.y, y);
        max_pt.z = (std::max)(max_pt.z, z);
    }

    Vec3 Center() const noexcept {
        return {
            0.5f * (min_pt.x + max_pt.x),
            0.5f * (min_pt.y + max_pt.y),
            0.5f * (min_pt.z + max_pt.z),
        };
    }

    float Radius() const noexcept {
        if (!valid) {
            return 1.0f;
        }
        const float dx = max_pt.x - min_pt.x;
        const float dy = max_pt.y - min_pt.y;
        const float dz = max_pt.z - min_pt.z;
        const float diag = std::sqrt(dx * dx + dy * dy + dz * dz);
        return (std::max)(0.5f * diag, 1e-4f);
    }
};

struct CadPart {
    std::string name;
    int32_t tree_node_index = -1;
    uint32_t index_start = 0;
    uint32_t index_count = 0;
    uint32_t edge_start = 0;
    uint32_t edge_count = 0;
    BoundingBox bounds;
    Vec3 explode_dir{0.0f, 0.0f, 0.0f};
    float explode_weight = 1.0f;
};

struct CadTreeNode {
    int32_t parent_index = -1; // -1 for root
    int32_t part_index = -1;   // >= 0 for geometry leaf in CadMesh::parts, -1 for assembly group
    std::string name;          // UTF-8 display name
    uint32_t face_count = 0;
    uint32_t triangle_count = 0;
};

struct CadMesh {
    std::string format;
    std::vector<CadVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<EdgeVertex> edge_vertices; // Line list pairs
    std::vector<CadPart> parts;            // Explodable & pickable components / solids / faces
    std::vector<CadTreeNode> tree_nodes;   // Assembly / part hierarchy for UI tree
    BoundingBox bounds;
    uint32_t face_count = 0;
    uint32_t solid_count = 0;

    uint32_t TriangleCount() const noexcept {
        return static_cast<uint32_t>(indices.size() / 3u);
    }

    uint32_t EdgeSegmentCount() const noexcept {
        return static_cast<uint32_t>(edge_vertices.size() / 2u);
    }

    bool Empty() const noexcept {
        return indices.size() < 3u || !bounds.valid;
    }

    void EnsureTreePopulated(const std::string& root_name) {
        if (!tree_nodes.empty()) return;
        CadTreeNode root{};
        root.parent_index = -1;
        root.part_index = -1;
        root.name = root_name.empty() ? "Model" : root_name;
        root.face_count = face_count;
        root.triangle_count = TriangleCount();
        tree_nodes.push_back(root);

        for (size_t i = 0; i < parts.size(); ++i) {
            CadTreeNode node{};
            node.parent_index = 0;
            node.part_index = static_cast<int32_t>(i);
            node.name = parts[i].name.empty() ? ("Part " + std::to_string(i + 1)) : parts[i].name;
            node.triangle_count = parts[i].index_count / 3u;
            parts[i].tree_node_index = static_cast<int32_t>(tree_nodes.size());
            tree_nodes.push_back(std::move(node));
        }
    }

    void FinalizeExplodeVectors() noexcept {
        if (parts.empty() && !indices.empty()) {
            CadPart whole{};
            whole.name = "Part 1";
            whole.index_start = 0;
            whole.index_count = static_cast<uint32_t>(indices.size());
            whole.edge_start = 0;
            whole.edge_count = static_cast<uint32_t>(edge_vertices.size());
            whole.bounds = bounds;
            parts.push_back(std::move(whole));
        }
        if (parts.size() <= 1u || !bounds.valid) {
            for (auto& p : parts) {
                p.explode_dir = {0.0f, 0.0f, 0.0f};
                p.explode_weight = 0.0f;
            }
            return;
        }

        const Vec3 asm_center = bounds.Center();
        const float asm_radius = bounds.Radius();

        for (size_t i = 0; i < parts.size(); ++i) {
            auto& part = parts[i];
            const Vec3 c = part.bounds.valid ? part.bounds.Center() : asm_center;
            float dx = c.x - asm_center.x;
            float dy = c.y - asm_center.y;
            float dz = c.z - asm_center.z;
            float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

            if (dist > asm_radius * 0.03f) {
                part.explode_dir = {dx / dist, dy / dist, dz / dist};
                part.explode_weight = 0.55f + 0.75f * (std::min)(dist / asm_radius, 1.5f);
            } else {
                const float t = static_cast<float>(i + 1u) / static_cast<float>(parts.size() + 1u);
                const float angle = static_cast<float>(i) * 2.3999632f;
                const float z = 1.0f - 2.0f * t;
                const float r = std::sqrt((std::max)(0.0f, 1.0f - z * z));
                part.explode_dir = {r * std::cos(angle), r * std::sin(angle), z};
                part.explode_weight = 0.45f + 0.35f * static_cast<float>(i % 3u);
            }
        }
    }
};

} // namespace pulse_cad
