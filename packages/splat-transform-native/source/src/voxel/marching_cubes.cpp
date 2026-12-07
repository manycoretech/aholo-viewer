#include "grid.h"
#include "marching_tables.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

namespace splat_transform::voxel {
namespace {
uint64_t hash_edge(const Eigen::Vector4i& key) noexcept {
    uint64_t a = (static_cast<uint64_t>(static_cast<uint32_t>(key[0])) << 32) | static_cast<uint32_t>(key[1]);
    uint64_t b = (static_cast<uint64_t>(static_cast<uint32_t>(key[2])) << 32) | static_cast<uint32_t>(key[3]);
    a *= 0x9e3779b97f4a7c15ull;
    b *= 0xbf58476d1ce4e5b9ull;
    uint64_t h = a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2));
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h;
}

class EdgeTable {
public:
    void clear() noexcept {
        this->size_ = 0;
        if (++this->stamp_ == 0) {
            for (auto& slot : this->slots_) {
                slot.stamp = 0;
            }
            this->stamp_ = 1;
        }
    }

    template<typename MakeValue>
    uint32_t find_or_insert(const Eigen::Vector4i& key, MakeValue&& make_value) {
        if (this->slots_.empty() || (this->size_ + 1) * 2 > this->slots_.size()) {
            this->grow();
        }
        const size_t mask = this->slots_.size() - 1;
        size_t pos = static_cast<size_t>(hash_edge(key)) & mask;
        for (;;) {
            auto& slot = this->slots_[pos];
            if (slot.stamp != this->stamp_) {
                const uint32_t value = make_value();
                slot.key = key;
                slot.value = value;
                slot.stamp = this->stamp_;
                ++this->size_;
                return value;
            }
            if (slot.key == key) {
                return slot.value;
            }
            pos = (pos + 1) & mask;
        }
    }

private:
    struct Slot {
        Eigen::Vector4i key = Eigen::Vector4i::Zero();
        uint32_t value = 0;
        uint32_t stamp = 0;
    };

    void grow() {
        const size_t capacity = this->slots_.empty() ? size_t { 1024 } : this->slots_.size() * 2;
        std::vector<Slot> next(capacity);
        const size_t mask = capacity - 1;
        for (const auto& slot : this->slots_) {
            if (slot.stamp != this->stamp_) {
                continue;
            }
            size_t pos = static_cast<size_t>(hash_edge(slot.key)) & mask;
            while (next[pos].stamp == 1) {
                pos = (pos + 1) & mask;
            }
            next[pos] = { slot.key, slot.value, 1 };
        }
        this->slots_ = std::move(next);
        this->stamp_ = 1;
    }

    std::vector<Slot> slots_;
    size_t size_ = 0;
    uint32_t stamp_ = 1;
};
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
        Eigen::Vector4i key(EDGES[edge].data());
        key.head<3>() += cell;
        EdgeTable& table =
            key[2] == top_z ? next_boundary : (current_bz > 0 && key[2] == bottom_z ? prev_boundary : interior);
        return table.find_or_insert(key, [&] {
            const auto id = static_cast<uint32_t>(output.positions.size() / 3);
            for (int32_t a = 0; a < 3; ++a) {
                float coordinate = bounds.min()[a] + key[a] * resolution;
                if (a == key[3]) {
                    coordinate += resolution * 0.5f;
                }
                output.positions.push_back(coordinate);
            }
            return id;
        });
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
