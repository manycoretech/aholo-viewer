export module splat_transform.voxel.mesh;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility.core;
import splat_transform.io.core;
import splat_transform.voxel.grid;

namespace splat_transform::voxel {
inline constexpr uint64_t MAX_COUNTING_PLANES = uint64_t { 1 } << 18;
inline constexpr uint64_t MAX_BITSET_WORDS = uint64_t { 1 } << 18;

template<int32_t Size>
std::strong_ordering vector_compare(
    const Eigen::Matrix<int32_t, Size, 1, Eigen::ColMajor, Size, 1>& a,
    const Eigen::Matrix<int32_t, Size, 1, Eigen::ColMajor, Size, 1>& b
) {
    for (int32_t i = 0; i < Size; ++i) {
        if (const auto order = a[i] <=> b[i]; order != 0) {
            return order;
        }
    }
    return std::strong_ordering::equal;
}
template<int32_t Size>
bool vector_less(
    const Eigen::Matrix<int32_t, Size, 1, Eigen::ColMajor, Size, 1>& a,
    const Eigen::Matrix<int32_t, Size, 1, Eigen::ColMajor, Size, 1>& b
) {
    return vector_compare(a, b) < 0;
}
Eigen::Vector3i global_point(int32_t axis, int32_t p, int32_t u, int32_t v) {
    if (axis == 0) {
        return { p, u, v };
    }
    if (axis == 1) {
        return { u, p, v };
    }
    return { u, v, p };
}
Eigen::Vector2i local_point(int32_t axis, const Eigen::Vector3i& point) {
    if (axis == 0) {
        return { point[1], point[2] };
    }
    if (axis == 1) {
        return { point[0], point[2] };
    }
    return { point[0], point[1] };
}
struct FaceCell {
    int32_t plane;
    Eigen::Vector2i cell;
    bool operator==(const FaceCell& other) const { return this->plane == other.plane && this->cell == other.cell; }
    std::strong_ordering operator<=>(const FaceCell& other) const {
        if (const auto order = this->plane <=> other.plane; order != 0) {
            return order;
        }
        return vector_compare(this->cell, other.cell);
    }
};
struct LinePoint {
    Eigen::Vector2i line;
    int32_t t;
    bool operator==(const LinePoint& other) const { return this->line == other.line && this->t == other.t; }
    std::strong_ordering operator<=>(const LinePoint& other) const {
        if (const auto order = vector_compare(this->line, other.line); order != 0) {
            return order;
        }
        return this->t <=> other.t;
    }
};
LinePoint line_point(int32_t axis, const Eigen::Vector3i& p) {
    if (axis == 0) {
        return { { p[1], p[2] }, p[0] };
    }
    if (axis == 1) {
        return { { p[0], p[2] }, p[1] };
    }
    return { { p[0], p[1] }, p[2] };
}
struct RawVertex {
    Eigen::Vector3i point;
    uint32_t index;
};
struct Rectangle {
    int32_t bucket, plane, u0, v0, u1, v1;
    std::array<Eigen::Vector3i, 4> corners() const {
        const int32_t axis = this->bucket / 2;
        return { global_point(axis, this->plane, this->u0, this->v0),
            global_point(axis, this->plane, this->u1, this->v0), global_point(axis, this->plane, this->u1, this->v1),
            global_point(axis, this->plane, this->u0, this->v1) };
    }
};
struct PlaneScratch {
    std::vector<uint64_t> bitset;
    std::vector<uint8_t> used;
    std::vector<size_t> row_indices;
};
void mesh_plane_bitset(
    int32_t bucket,
    int32_t plane,
    std::span<const Eigen::Vector2i> cells,
    int32_t u_min,
    int32_t v_min,
    size_t width_span,
    size_t height_span,
    size_t v_words,
    std::vector<uint64_t>& bitset,
    std::vector<Rectangle>& rectangles
) {
    bitset.assign(width_span * v_words, 0);
    for (const auto& cell : cells) {
        const auto du = static_cast<size_t>(cell.x() - u_min);
        const auto dv = static_cast<size_t>(cell.y() - v_min);
        bitset[du * v_words + (dv >> 6)] |= uint64_t { 1 } << (dv & 63);
    }
    auto has = [&](size_t du, size_t dv) -> bool {
        return ((bitset[du * v_words + (dv >> 6)] >> (dv & 63)) & 1) != 0;
    };
    for (size_t du = 0; du < width_span; ++du) {
        const size_t base = du * v_words;
        for (size_t word_index = 0; word_index < v_words; ++word_index) {
            while (const uint64_t bits = bitset[base + word_index]) {
                const size_t dv = word_index * 64 + static_cast<size_t>(std::countr_zero(bits));
                size_t width = 1;
                while (du + width < width_span && has(du + width, dv)) {
                    ++width;
                }
                size_t height = 1;
                while (dv + height < height_span) {
                    bool all = true;
                    for (size_t dx = 0; dx < width; ++dx) {
                        if (!has(du + dx, dv + height)) {
                            all = false;
                            break;
                        }
                    }
                    if (!all) {
                        break;
                    }
                    ++height;
                }
                const size_t end = dv + height;
                const size_t first_word = dv >> 6;
                const size_t last_word = (end - 1) >> 6;
                const uint64_t first_mask = ~uint64_t { 0 } << (dv & 63);
                const uint64_t last_mask = ~uint64_t { 0 } >> ((64 - (end & 63)) & 63);
                for (size_t dx = 0; dx < width; ++dx) {
                    const size_t column = (du + dx) * v_words;
                    if (first_word == last_word) {
                        bitset[column + first_word] &= ~(first_mask & last_mask);
                    } else {
                        bitset[column + first_word] &= ~first_mask;
                        for (size_t word = first_word + 1; word < last_word; ++word) {
                            bitset[column + word] = 0;
                        }
                        bitset[column + last_word] &= ~last_mask;
                    }
                }
                const int32_t u = u_min + static_cast<int32_t>(du);
                const int32_t v = v_min + static_cast<int32_t>(dv);
                rectangles.push_back(
                    { bucket, plane, u, v, u + static_cast<int32_t>(width), v + static_cast<int32_t>(height) }
                );
            }
        }
    }
}
void mesh_plane_sparse(
    int32_t bucket,
    int32_t plane,
    std::span<Eigen::Vector2i> cells,
    bool already_sorted,
    PlaneScratch& scratch,
    std::vector<Rectangle>& rectangles
) {
    if (!already_sorted) {
        std::ranges::sort(cells, vector_less<2>);
    }
    auto& used = scratch.used;
    auto& row_indices = scratch.row_indices;
    used.assign(cells.size(), 0);
    auto find_cell = [&](int32_t u, int32_t v, size_t start) -> size_t {
        const Eigen::Vector2i target { u, v };
        const auto sub = cells.subspan(start);
        const auto it = std::ranges::lower_bound(sub, target, vector_less<2>);
        if (it == sub.end() || *it != target) {
            return cells.size();
        }
        const auto index = start + static_cast<size_t>(it - sub.begin());
        return used[index] ? cells.size() : index;
    };
    for (size_t cursor = 0; cursor < cells.size(); ++cursor) {
        if (used[cursor]) {
            continue;
        }
        const int32_t u = cells[cursor].x(), v = cells[cursor].y();
        row_indices.clear();
        row_indices.push_back(cursor);
        int32_t width = 1;
        while (true) {
            const size_t next = find_cell(u + width, v, row_indices.back() + 1);
            if (next == cells.size()) {
                break;
            }
            row_indices.push_back(next);
            ++width;
        }
        int32_t height = 1;
        while (true) {
            bool all = true;
            for (int32_t dx = 0; dx < width; ++dx) {
                const size_t index = row_indices[static_cast<size_t>(dx)] + static_cast<size_t>(height);
                const Eigen::Vector2i target { u + dx, v + height };
                if (index >= cells.size() || used[index] || cells[index] != target) {
                    all = false;
                    break;
                }
            }
            if (!all) {
                break;
            }
            ++height;
        }
        for (const size_t column_start : row_indices) {
            std::fill_n(used.begin() + static_cast<std::ptrdiff_t>(column_start), height, uint8_t { 1 });
        }
        rectangles.push_back({ bucket, plane, u, v, u + width, v + height });
    }
}
void mesh_plane(
    int32_t bucket,
    int32_t plane,
    std::span<Eigen::Vector2i> cells,
    bool already_sorted,
    PlaneScratch& scratch,
    std::vector<Rectangle>& rectangles
) {
    if (cells.size() == 1) {
        const auto& cell = cells[0];
        rectangles.push_back({ bucket, plane, cell.x(), cell.y(), cell.x() + 1, cell.y() + 1 });
        return;
    }
    Eigen::Vector2i minimum = cells[0], maximum = cells[0];
    for (const auto& cell : cells) {
        minimum = minimum.cwiseMin(cell);
        maximum = maximum.cwiseMax(cell);
    }
    const uint64_t width_span = static_cast<uint64_t>(static_cast<int64_t>(maximum.x()) - minimum.x()) + 1;
    const uint64_t height_span = static_cast<uint64_t>(static_cast<int64_t>(maximum.y()) - minimum.y()) + 1;
    const uint64_t v_words = (height_span + 63) / 64;
    const uint64_t word_limit = std::min(MAX_BITSET_WORDS, std::max<uint64_t>(cells.size() * 4, 256));
    if (v_words <= word_limit / width_span) {
        mesh_plane_bitset(
            bucket, plane, cells, minimum.x(), minimum.y(), static_cast<size_t>(width_span),
            static_cast<size_t>(height_span), static_cast<size_t>(v_words), scratch.bitset, rectangles
        );
    } else {
        mesh_plane_sparse(bucket, plane, cells, already_sorted, scratch, rectangles);
    }
}

export Mesh voxel_faces(const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution) {
    std::array<std::vector<FaceCell>, 6> buckets;
    for (auto index : grid.active_blocks()) {
        const auto block = grid.block_point(index);
        auto bits = grid.mask(index);
        while (bits) {
            const int32_t bit = std::countr_zero(bits);
            bits &= bits - 1;
            const Eigen::Vector3i p { block[0] * 4 + bit % 4, block[1] * 4 + bit / 4 % 4, block[2] * 4 + bit / 16 };
            for (int32_t axis = 0; axis < 3; ++axis) {
                const auto local = local_point(axis, p);
                for (int32_t side = 0; side < 2; ++side) {
                    auto neighbor = p;
                    neighbor[axis] += side ? 1 : -1;
                    if (grid.get(neighbor)) {
                        continue;
                    }
                    buckets[axis * 2 + side].push_back({ p[axis] + side, local });
                }
            }
        }
    }
    std::vector<Rectangle> rectangles;
    PlaneScratch scratch;
    std::vector<Eigen::Vector2i> grouped;
    std::vector<size_t> offsets, write_offsets;
    for (int32_t bucket = 0; bucket < 6; ++bucket) {
        auto& bucket_cells = buckets[bucket];
        if (bucket_cells.empty()) {
            continue;
        }
        int32_t min_plane = bucket_cells[0].plane, max_plane = bucket_cells[0].plane;
        for (const auto& cell : bucket_cells) {
            min_plane = std::min(min_plane, cell.plane);
            max_plane = std::max(max_plane, cell.plane);
        }
        const uint64_t plane_span = static_cast<uint64_t>(static_cast<int64_t>(max_plane) - min_plane) + 1;
        if (plane_span <= MAX_COUNTING_PLANES && plane_span <= std::max<uint64_t>(bucket_cells.size() * 4, 4096)) {
            offsets.assign(static_cast<size_t>(plane_span) + 1, 0);
            for (const auto& cell : bucket_cells) {
                ++offsets[static_cast<size_t>(cell.plane - min_plane) + 1];
            }
            for (size_t i = 1; i < offsets.size(); ++i) {
                offsets[i] += offsets[i - 1];
            }
            grouped.resize(bucket_cells.size());
            write_offsets = offsets;
            for (const auto& cell : bucket_cells) {
                const auto slot = static_cast<size_t>(cell.plane - min_plane);
                grouped[write_offsets[slot]++] = cell.cell;
            }
            std::vector<FaceCell>().swap(bucket_cells);
            for (size_t i = 0; i < plane_span; ++i) {
                const size_t begin = offsets[i], end = offsets[i + 1];
                if (begin == end) {
                    continue;
                }
                mesh_plane(
                    bucket, min_plane + static_cast<int32_t>(i), std::span(grouped.data() + begin, end - begin), false,
                    scratch, rectangles
                );
            }
        } else {
            std::ranges::sort(bucket_cells);
            for (size_t begin = 0; begin < bucket_cells.size();) {
                const int32_t plane = bucket_cells[begin].plane;
                size_t end = begin + 1;
                while (end < bucket_cells.size() && bucket_cells[end].plane == plane) {
                    ++end;
                }
                grouped.resize(end - begin);
                for (size_t i = begin; i < end; ++i) {
                    grouped[i - begin] = bucket_cells[i].cell;
                }
                mesh_plane(bucket, plane, grouped, true, scratch, rectangles);
                begin = end;
            }
            std::vector<FaceCell>().swap(bucket_cells);
        }
    }
    std::vector<Eigen::Vector2i>().swap(grouped);
    std::vector<size_t>().swap(offsets);
    std::vector<size_t>().swap(write_offsets);
    scratch = {};

    std::array<std::vector<LinePoint>, 3> lines;
    std::array<size_t, 3> line_counts {};
    for (const auto& rectangle : rectangles) {
        const int32_t plane_axis = rectangle.bucket / 2;
        for (int32_t axis = 0; axis < 3; ++axis) {
            if (axis != plane_axis) {
                line_counts[axis] += 4;
            }
        }
    }
    for (int32_t axis = 0; axis < 3; ++axis) {
        lines[axis].reserve(line_counts[axis]);
    }
    for (const auto& rectangle : rectangles) {
        const auto corners = rectangle.corners();
        for (int32_t edge = 0; edge < 4; ++edge) {
            const auto& a = corners[edge];
            const auto& b = corners[(edge + 1) % 4];
            const int32_t axis = a[0] != b[0] ? 0 : a[1] != b[1] ? 1
                                                                 : 2;
            lines[axis].push_back(line_point(axis, a));
            lines[axis].push_back(line_point(axis, b));
        }
    }
    for (auto& axis_lines : lines) {
        std::ranges::sort(axis_lines);
        const auto dup = std::ranges::unique(axis_lines);
        axis_lines.erase(dup.begin(), dup.end());
    }

    Mesh output;
    std::vector<RawVertex> raw_vertices;
    raw_vertices.reserve(rectangles.size() * 4);
    std::vector<Eigen::Vector3i> perimeter_points;
    std::vector<Eigen::Vector2i> uv;
    std::vector<size_t> previous, next;
    for (const auto& rectangle : rectangles) {
        const int32_t plane_axis = rectangle.bucket / 2;
        const auto corners = rectangle.corners();
        perimeter_points.clear();
        uv.clear();
        for (int32_t edge = 0; edge < 4; ++edge) {
            const auto& a = corners[edge];
            const auto& b = corners[(edge + 1) % 4];
            const int32_t axis = a[0] != b[0] ? 0 : a[1] != b[1] ? 1
                                                                 : 2;
            const auto& axis_lines = lines[axis];
            const int32_t t_min = std::min(a[axis], b[axis]);
            const int32_t t_max = std::max(a[axis], b[axis]);
            auto key = line_point(axis, a);
            key.t = t_min;
            const auto begin = std::ranges::lower_bound(axis_lines, key);
            auto end = begin;
            while (end != axis_lines.end() && end->line == key.line && end->t <= t_max) {
                ++end;
            }
            auto emit_point = [&](int32_t t) {
                auto p = a;
                p[axis] = t;
                if (!perimeter_points.empty() && perimeter_points.back() == p) {
                    return;
                }
                perimeter_points.push_back(p);
                uv.push_back(local_point(plane_axis, p));
            };
            if (a[axis] <= b[axis]) {
                for (auto it = begin; it != end; ++it) {
                    emit_point(it->t);
                }
            } else {
                for (auto it = end; it != begin;) {
                    --it;
                    emit_point(it->t);
                }
            }
        }
        if (perimeter_points.size() > 1 && perimeter_points.front() == perimeter_points.back()) {
            perimeter_points.pop_back();
            uv.pop_back();
        }
        if (perimeter_points.size() < 3) {
            continue;
        }
        const auto base_index = static_cast<uint32_t>(raw_vertices.size());
        for (const auto& p : perimeter_points) {
            raw_vertices.push_back({ p, static_cast<uint32_t>(raw_vertices.size()) });
        }
        const bool ccw = static_cast<bool>(rectangle.bucket % 2) == (plane_axis != 1);
        auto append = [&](size_t a, size_t b, size_t c) {
            output.indices.append_range(
                std::array { base_index + static_cast<uint32_t>(a), base_index + static_cast<uint32_t>(ccw ? b : c),
                    base_index + static_cast<uint32_t>(ccw ? c : b) }
            );
        };
        auto convex = [&](size_t a, size_t b, size_t c) {
            const Eigen::Vector2i ab = uv[b] - uv[a], ac = uv[c] - uv[a];
            return static_cast<int64_t>(ab.x()) * ac.y() - static_cast<int64_t>(ab.y()) * ac.x() > 0;
        };
        const size_t count = perimeter_points.size();
        previous.resize(count);
        next.resize(count);
        for (size_t i = 0; i < count; ++i) {
            previous[i] = (i + count - 1) % count;
            next[i] = (i + 1) % count;
        }
        size_t remaining = count, current = 0, attempts = 0;
        while (remaining > 3 && attempts < remaining) {
            const auto prev = previous[current], after = next[current];
            if (convex(prev, current, after) && convex(prev, after, next[after])) {
                append(prev, current, after);
                next[prev] = after;
                previous[after] = prev;
                current = after;
                --remaining;
                attempts = 0;
            } else {
                current = after;
                ++attempts;
            }
        }
        if (remaining == 3 && convex(current, next[current], next[next[current]])) {
            append(current, next[current], next[next[current]]);
        }
    }
    std::array<std::vector<LinePoint>, 3>().swap(lines);
    std::vector<Rectangle>().swap(rectangles);

    if (!raw_vertices.empty()) {
        std::ranges::sort(raw_vertices, [](const RawVertex& a, const RawVertex& b) {
            return vector_less(a.point, b.point);
        });
        std::vector<uint32_t> remap(raw_vertices.size());
        uint32_t unique_count = 0;
        for (size_t i = 0; i < raw_vertices.size(); ++i) {
            if (i == 0 || raw_vertices[i].point != raw_vertices[i - 1].point) {
                for (int32_t axis = 0; axis < 3; ++axis) {
                    output.positions.push_back(
                        static_cast<float>(bounds.min()[axis] + raw_vertices[i].point[axis] * resolution)
                    );
                }
                ++unique_count;
            }
            remap[raw_vertices[i].index] = unique_count - 1;
        }
        for (auto& index : output.indices) {
            index = remap[index];
        }
    }
    return output;
}

export std::vector<std::byte> encode_glb(const Mesh& mesh) {
    if (mesh.positions.empty() || mesh.indices.empty()) {
        return {};
    }
    std::array<float, 3> minimum, maximum;
    minimum.fill(std::numeric_limits<float>::infinity());
    maximum.fill(-std::numeric_limits<float>::infinity());
    for (size_t i = 0; i < mesh.positions.size(); ++i) {
        minimum[i % 3] = std::min(minimum[i % 3], mesh.positions[i]);
        maximum[i % 3] = std::max(maximum[i % 3], mesh.positions[i]);
    }
    const size_t position_bytes = mesh.positions.size() * 4, index_bytes = mesh.indices.size() * 4;
    const io::Json gltf { { "asset", { { "version", "2.0" }, { "generator", "splat-transform" } } }, { "scene", 0 },
        { "scenes", io::Json::array({ { { "nodes", io::Json::array({ 0 }) } } }) },
        { "nodes", io::Json::array({ { { "mesh", 0 } } }) },
        { "meshes", io::Json::array(
                        { { { "primitives",
                            io::Json::array({ { { "attributes", { { "POSITION", 0 } } }, { "indices", 1 } } }) } } }
                    ) },
        { "accessors", io::Json::array(
                           { { { "bufferView", 0 }, { "componentType", 5126 }, { "count", mesh.positions.size() / 3 },
                                 { "type", "VEC3" }, { "min", minimum }, { "max", maximum } },
                               { { "bufferView", 1 }, { "componentType", 5125 }, { "count", mesh.indices.size() },
                                   { "type", "SCALAR" } } }
                       ) },
        { "bufferViews",
            io::Json::array(
                { { { "buffer", 0 }, { "byteOffset", 0 }, { "byteLength", position_bytes }, { "target", 34962 } },
                    { { "buffer", 0 }, { "byteOffset", position_bytes }, { "byteLength", index_bytes },
                        { "target", 34963 } } }
            ) },
        { "buffers", io::Json::array({ { { "byteLength", position_bytes + index_bytes } } }) } };
    auto json = gltf.dump();
    json.resize((json.size() + 3) & ~size_t { 3 }, ' ');
    io::Bytes output;
    for (auto value : { 0x46546c67u, 2u, static_cast<uint32_t>(28 + json.size() + position_bytes + index_bytes),
             static_cast<uint32_t>(json.size()), 0x4e4f534au }) {
        io::append(output, value);
    }
    output.append_range(std::as_bytes(std::span(json)));
    io::append(output, static_cast<uint32_t>(position_bytes + index_bytes));
    io::append(output, 0x004e4942u);
    for (auto value : mesh.positions) {
        io::append(output, value);
    }
    for (auto value : mesh.indices) {
        io::append(output, value);
    }
    return output;
}
} // namespace splat_transform::voxel
