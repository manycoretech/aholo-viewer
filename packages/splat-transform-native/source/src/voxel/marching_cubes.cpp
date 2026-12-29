#include "grid.h"
#include "marching_tables.h"
#include <ankerl/unordered_dense.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace splat_transform::voxel {
namespace {
struct EdgeHash {
    using is_avalanching = void;
    uint64_t operator()(const std::array<int32_t, 4>& key) const noexcept {
        const uint64_t a =
            (static_cast<uint64_t>(static_cast<uint32_t>(key[0])) << 32) | static_cast<uint32_t>(key[1]);
        const uint64_t b =
            (static_cast<uint64_t>(static_cast<uint32_t>(key[2])) << 32) | static_cast<uint32_t>(key[3]);
        return ankerl::unordered_dense::hash<uint64_t> {}(a ^ (b * 0x9e3779b97f4a7c15ull));
    }
};
using EdgeTable = ankerl::unordered_dense::map<std::array<int32_t, 4>, uint32_t, EdgeHash>;
} // namespace

Mesh marching_cubes(const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution) {
    constexpr std::array<int32_t, 3> CORNERS[8] { { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 0, 1 },
        { 1, 0, 1 }, { 1, 1, 1 }, { 0, 1, 1 } };
    constexpr std::array<int32_t, 4> EDGES[12] { { 0, 0, 0, 0 }, { 1, 0, 0, 1 }, { 0, 1, 0, 0 }, { 0, 0, 0, 1 },
        { 0, 0, 1, 0 }, { 1, 0, 1, 1 }, { 0, 1, 1, 0 }, { 0, 0, 1, 1 }, { 0, 0, 0, 2 }, { 1, 0, 0, 2 }, { 1, 1, 0, 2 },
        { 0, 1, 0, 2 } };
    // Vertex numbering sets the processing order of the greedy coplanar merger.
    const auto occupied = grid.active_blocks();
    std::vector<uint32_t> active;
    active.reserve(occupied.size() * 8);
    const uint32_t stride_y = static_cast<uint32_t>(grid.blocks[0]);
    const uint32_t stride_z = stride_y * static_cast<uint32_t>(grid.blocks[1]);
    for (auto index : occupied) {
        const auto p = grid.block_point(index);
        for (int32_t z = -1; z <= 0; ++z) {
            if (z < 0 && p[2] == 0) {
                continue;
            }
            const uint32_t z_index = index - (z < 0 ? stride_z : 0u);
            for (int32_t y = -1; y <= 0; ++y) {
                if (y < 0 && p[1] == 0) {
                    continue;
                }
                const uint32_t yz_index = z_index - (y < 0 ? stride_y : 0u);
                for (int32_t x = -1; x <= 0; ++x) {
                    if (x < 0 && p[0] == 0) {
                        continue;
                    }
                    active.push_back(yz_index - (x < 0 ? 1u : 0u));
                }
            }
        }
    }
    std::ranges::sort(active);
    active.erase(std::ranges::unique(active).begin(), active.end());

    Mesh output;
    // Active blocks are ordered by ascending block Z, so only edges on the top Z boundary
    // plane (bz * 4 + 4) can be shared with slice bz + 1; all lower edges expire after slice bz.
    EdgeTable prev_boundary, interior, next_boundary;
    int32_t current_bz = -1;
    int32_t bottom_z = 0;
    int32_t top_z = 0;
    auto vertex = [&](Eigen::Vector3i cell, int32_t edge) {
        const std::array<int32_t, 4> key {
            cell[0] + EDGES[edge][0], cell[1] + EDGES[edge][1], cell[2] + EDGES[edge][2], EDGES[edge][3]
        };
        EdgeTable& table =
            key[2] == top_z ? next_boundary : (current_bz > 0 && key[2] == bottom_z ? prev_boundary : interior);
        auto [it, inserted] = table.try_emplace(key, 0u);
        if (inserted) {
            const auto id = static_cast<uint32_t>(output.positions.size() / 3);
            for (int32_t a = 0; a < 3; ++a) {
                float coordinate = bounds.min()[a] + key[a] * resolution;
                if (a == key[3]) {
                    coordinate += resolution * 0.5f;
                }
                output.positions.push_back(coordinate);
            }
            it->second = id;
        }
        return it->second;
    };
    for (auto index : active) {
        const auto block = grid.block_point(index);
        if (block[2] != current_bz) {
            if (current_bz >= 0 && block[2] == current_bz + 1) {
                std::swap(prev_boundary, next_boundary);
                next_boundary.clear();
                interior.clear();
            } else {
                prev_boundary.clear();
                interior.clear();
                next_boundary.clear();
            }
            current_bz = block[2];
            bottom_z = current_bz * 4;
            top_z = bottom_z + 4;
        }
        Eigen::Vector3i minimum, maximum;
        for (int32_t a = 0; a < 3; ++a) {
            minimum[a] = block[a] == 0 ? -1 : block[a] * 4;
            maximum[a] = block[a] * 4 + 4;
        }
        for (int32_t z = minimum[2]; z < maximum[2]; ++z) {
            for (int32_t y = minimum[1]; y < maximum[1]; ++y) {
                for (int32_t x = minimum[0]; x < maximum[0]; ++x) {
                    const Eigen::Vector3i cell { x, y, z };
                    uint32_t cube = 0;
                    for (uint32_t corner = 0; corner < 8; ++corner) {
                        const auto p = CORNERS[corner];
                        if (grid.get({ x + p[0], y + p[1], z + p[2] })) {
                            cube |= 1u << corner;
                        }
                    }
                    if (cube == 0 || cube == 255) {
                        continue;
                    }
                    std::array<uint32_t, 12> edge_vertices {};
                    std::array<bool, 12> needed {};
                    for (auto edge : TRI_TABLE[cube]) {
                        if (edge >= 0) {
                            needed[edge] = true;
                        }
                    }
                    for (int32_t edge = 0; edge < 12; ++edge) {
                        if (needed[edge]) {
                            edge_vertices[edge] = vertex(cell, edge);
                        }
                    }
                    for (int32_t i = 0; i < 16 && TRI_TABLE[cube][i] >= 0; i += 3) {
                        output.indices.insert(
                            output.indices.end(),
                            { edge_vertices[TRI_TABLE[cube][i]], edge_vertices[TRI_TABLE[cube][i + 2]],
                                edge_vertices[TRI_TABLE[cube][i + 1]] }
                        );
                    }
                }
            }
        }
    }
    return output;
}
} // namespace splat_transform::voxel
