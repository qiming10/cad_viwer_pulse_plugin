#include "worker/loaders/stl_loader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string_view>
#include <unordered_map>

namespace pulse_cad {
namespace {

constexpr uint32_t kMaxStlTriangles = 8'000'000u;
constexpr uint64_t kMaxStlFileBytes = 512ull * 1024ull * 1024ull;

struct RawTri {
    Vec3 a, b, c;
    Vec3 n;
};

Vec3 ComputeNormal(const Vec3& a, const Vec3& b, const Vec3& c) noexcept {
    const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
    const float vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
    float nx = uy * vz - uz * vy;
    float ny = uz * vx - ux * vz;
    float nz = ux * vy - uy * vx;
    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (len > 1e-12f && std::isfinite(len)) {
        return {nx / len, ny / len, nz / len};
    }
    return {0.0f, 0.0f, 1.0f};
}

struct QuantKey {
    int64_t x, y, z;
    bool operator==(const QuantKey& o) const noexcept { return x == o.x && y == o.y && z == o.z; }
};

struct QuantKeyHash {
    size_t operator()(const QuantKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(k.x) * 73856093ull;
        h ^= static_cast<uint64_t>(k.y) * 19349663ull;
        h ^= static_cast<uint64_t>(k.z) * 83492791ull;
        return static_cast<size_t>(h);
    }
};

struct DisjointSet {
    std::vector<uint32_t> parent;
    explicit DisjointSet(size_t n) : parent(n) {
        std::iota(parent.begin(), parent.end(), 0u);
    }
    uint32_t Find(uint32_t x) noexcept {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    }
    void Unite(uint32_t a, uint32_t b) noexcept {
        a = Find(a);
        b = Find(b);
        if (a != b) parent[b] = a;
    }
};

void BuildPartsFromTriangles(const std::vector<RawTri>& tris, CadMesh& out_mesh) {
    constexpr Color4 kDefaultStlColor{0.62f, 0.72f, 0.84f, 1.0f};
    if (tris.empty()) return;

    BoundingBox overall;
    for (const auto& t : tris) {
        overall.Expand(t.a.x, t.a.y, t.a.z);
        overall.Expand(t.b.x, t.b.y, t.b.z);
        overall.Expand(t.c.x, t.c.y, t.c.z);
    }
    const float radius = overall.Radius();
    const float inv_eps = 1.0f / (std::max)(radius * 1e-4f, 1e-5f);

    std::vector<std::vector<uint32_t>> groups;

    // Partition into connected bodies via vertex welding for reasonable triangle budgets.
    if (tris.size() <= 400'000u) {
        DisjointSet dsu(tris.size());
        std::unordered_map<QuantKey, uint32_t, QuantKeyHash> vert_owner;
        vert_owner.reserve(tris.size());
        auto touch = [&](const Vec3& p, uint32_t tri_idx) {
            const QuantKey key{
                static_cast<int64_t>(std::llround(p.x * inv_eps)),
                static_cast<int64_t>(std::llround(p.y * inv_eps)),
                static_cast<int64_t>(std::llround(p.z * inv_eps)),
            };
            auto [it, inserted] = vert_owner.emplace(key, tri_idx);
            if (!inserted) {
                dsu.Unite(it->second, tri_idx);
            }
        };
        for (uint32_t i = 0; i < static_cast<uint32_t>(tris.size()); ++i) {
            touch(tris[i].a, i);
            touch(tris[i].b, i);
            touch(tris[i].c, i);
        }
        std::unordered_map<uint32_t, size_t> root_to_group;
        for (uint32_t i = 0; i < static_cast<uint32_t>(tris.size()); ++i) {
            const uint32_t r = dsu.Find(i);
            auto [it, inserted] = root_to_group.emplace(r, groups.size());
            if (inserted) groups.emplace_back();
            groups[it->second].push_back(i);
        }
    }

    bool used_face_groups = false;
    // If single connected body, partition by coarse normal orientation so Exploded View still separates faces cleanly.
    if (groups.size() <= 1u && tris.size() <= 400'000u) {
        used_face_groups = true;
        groups.clear();
        std::unordered_map<int, size_t> dir_to_group;
        for (uint32_t i = 0; i < static_cast<uint32_t>(tris.size()); ++i) {
            const Vec3& n = tris[i].n;
            const int qx = static_cast<int>(std::llround(n.x * 2.0f)) + 2;
            const int qy = static_cast<int>(std::llround(n.y * 2.0f)) + 2;
            const int qz = static_cast<int>(std::llround(n.z * 2.0f)) + 2;
            const int bucket = (qx * 25) + (qy * 5) + qz;
            auto [it, inserted] = dir_to_group.emplace(bucket, groups.size());
            if (inserted) groups.emplace_back();
            groups[it->second].push_back(i);
        }
    }

    if (groups.empty()) {
        groups.emplace_back(tris.size());
        std::iota(groups[0].begin(), groups[0].end(), 0u);
    }

    out_mesh.vertices.reserve(tris.size() * 3u);
    out_mesh.indices.reserve(tris.size() * 3u);
    out_mesh.parts.reserve(groups.size());

    size_t part_num = 1;
    for (const auto& grp : groups) {
        if (grp.empty()) continue;
        CadPart part{};
        part.name = (used_face_groups ? "面组 " : "实体 ") + std::to_string(part_num++);
        part.index_start = static_cast<uint32_t>(out_mesh.indices.size());
        for (uint32_t ti : grp) {
            const auto& t = tris[ti];
            const uint32_t base = static_cast<uint32_t>(out_mesh.vertices.size());
            out_mesh.vertices.push_back({t.a.x, t.a.y, t.a.z, t.n.x, t.n.y, t.n.z, kDefaultStlColor.r, kDefaultStlColor.g, kDefaultStlColor.b, kDefaultStlColor.a});
            out_mesh.vertices.push_back({t.b.x, t.b.y, t.b.z, t.n.x, t.n.y, t.n.z, kDefaultStlColor.r, kDefaultStlColor.g, kDefaultStlColor.b, kDefaultStlColor.a});
            out_mesh.vertices.push_back({t.c.x, t.c.y, t.c.z, t.n.x, t.n.y, t.n.z, kDefaultStlColor.r, kDefaultStlColor.g, kDefaultStlColor.b, kDefaultStlColor.a});
            out_mesh.indices.push_back(base);
            out_mesh.indices.push_back(base + 1u);
            out_mesh.indices.push_back(base + 2u);
            part.bounds.Expand(t.a.x, t.a.y, t.a.z);
            part.bounds.Expand(t.b.x, t.b.y, t.b.z);
            part.bounds.Expand(t.c.x, t.c.y, t.c.z);
            out_mesh.bounds.Expand(t.a.x, t.a.y, t.a.z);
            out_mesh.bounds.Expand(t.b.x, t.b.y, t.b.z);
            out_mesh.bounds.Expand(t.c.x, t.c.y, t.c.z);
        }
        part.index_count = static_cast<uint32_t>(out_mesh.indices.size()) - part.index_start;
        out_mesh.parts.push_back(std::move(part));
    }

    out_mesh.format = "STL";
    out_mesh.face_count = out_mesh.TriangleCount();
    out_mesh.solid_count = static_cast<uint32_t>(out_mesh.parts.size());
    out_mesh.FinalizeExplodeVectors();
    out_mesh.EnsureTreePopulated("STL 网格模型");
}

bool TryLoadBinaryStl(const std::vector<uint8_t>& bytes, CadMesh& out_mesh) {
    if (bytes.size() < 84u) {
        return false;
    }
    uint32_t tri_count = 0;
    std::memcpy(&tri_count, bytes.data() + 80u, sizeof(tri_count));
    if (tri_count == 0 || tri_count > kMaxStlTriangles) {
        return false;
    }
    const uint64_t expected_size = 84ull + static_cast<uint64_t>(tri_count) * 50ull;
    if (bytes.size() != expected_size) {
        return false;
    }

    std::vector<RawTri> tris;
    tris.reserve(tri_count);
    const uint8_t* ptr = bytes.data() + 84u;
    for (uint32_t i = 0; i < tri_count; ++i, ptr += 50u) {
        float vals[12];
        std::memcpy(vals, ptr, sizeof(vals));
        const Vec3 a{vals[3], vals[4], vals[5]};
        const Vec3 b{vals[6], vals[7], vals[8]};
        const Vec3 c{vals[9], vals[10], vals[11]};
        if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(a.z) ||
            !std::isfinite(b.x) || !std::isfinite(b.y) || !std::isfinite(b.z) ||
            !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z)) {
            continue;
        }
        tris.push_back({a, b, c, ComputeNormal(a, b, c)});
    }
    BuildPartsFromTriangles(tris, out_mesh);
    return !out_mesh.Empty();
}

bool TryLoadAsciiStl(const std::vector<uint8_t>& bytes, CadMesh& out_mesh) {
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    std::array<Vec3, 3> tri{};
    size_t vcount = 0;
    bool in_facet = false;
    std::vector<RawTri> tris;

    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos) continue;
        line.remove_prefix(first);
        const auto keyword = line.substr(0, line.find_first_of(" \t\r"));
        if (keyword == "facet") {
            if (in_facet || tris.size() >= kMaxStlTriangles) return false;
            in_facet = true;
            vcount = 0;
        } else if (keyword == "vertex") {
            if (!in_facet || vcount == tri.size()) return false;
            std::istringstream vstream{std::string(line.substr(keyword.size()))};
            Vec3 p{};
            if (!(vstream >> p.x >> p.y >> p.z) ||
                !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return false;
            tri[vcount++] = p;
        } else if (keyword == "endfacet") {
            if (!in_facet || vcount != tri.size()) return false;
            tris.push_back({tri[0], tri[1], tri[2], ComputeNormal(tri[0], tri[1], tri[2])});
            in_facet = false;
        } else if (keyword == "endsolid" && in_facet) {
            return false;
        }
    }
    if (in_facet) return false;
    BuildPartsFromTriangles(tris, out_mesh);
    return !out_mesh.Empty();
}

} // namespace

bool LoadStlFile(const std::filesystem::path& path, CadMesh& out_mesh, std::string& error) {
    out_mesh = {};
    std::error_code ec;
    const auto file_size = std::filesystem::file_size(path, ec);
    if (ec || file_size == 0) {
        error = "STL file is empty or unreadable.";
        return false;
    }
    if (file_size > kMaxStlFileBytes) {
        error = "STL file exceeds 512 MiB preview safety budget.";
        return false;
    }

    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "Failed to open STL file.";
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(file_size));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        error = "Failed to read STL bytes.";
        return false;
    }

    if (TryLoadBinaryStl(bytes, out_mesh)) {
        return true;
    }
    out_mesh = {};
    if (TryLoadAsciiStl(bytes, out_mesh)) {
        return true;
    }
    error = "File is neither a valid binary nor ASCII STL mesh.";
    return false;
}

} // namespace pulse_cad
