export module splat_transform.io.ply;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility.core;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io.core;
import splat_transform.io.stream_reader;

namespace splat_transform::io {
struct Property {
    std::string type;
    std::string name;
};

struct Element {
    std::string name;
    size_t count = 0;
    std::vector<Property> properties;
};

inline constexpr size_t PLY_PARALLEL_CHUNK_BYTES = 16 * 1024 * 1024;
inline constexpr size_t PLY_HEADER_BUFFER_SIZE = 256 * 1024;
inline constexpr size_t MISSING_FLOAT_OFFSET = std::numeric_limits<size_t>::max();
using FloatOffsetTable = std::array<size_t, splat::ShOffset + splat::SH_COUNTS.back()>;

struct Header {
    bool little = true;
    bool compressed = false;
    std::vector<Element> elements;
};

enum class ScalarKind : uint8_t {
    Float,
    Double,
    UChar,
    Char,
    UShort,
    Short,
    UInt,
    Int
};

struct PropertyLayout {
    ScalarKind kind;
    size_t offset;
    int32_t column;
};

struct VertexLayout {
    size_t stride = 0;
    bool little = true;
    bool native_float = false;
    FloatOffsetTable float_offsets {};
    std::vector<PropertyLayout> properties;
};

ScalarKind parse_scalar_kind(const std::string& type) {
    if (type == "float") {
        return ScalarKind::Float;
    }
    if (type == "double") {
        return ScalarKind::Double;
    }
    if (type == "uchar") {
        return ScalarKind::UChar;
    }
    if (type == "char") {
        return ScalarKind::Char;
    }
    if (type == "ushort") {
        return ScalarKind::UShort;
    }
    if (type == "short") {
        return ScalarKind::Short;
    }
    if (type == "uint") {
        return ScalarKind::UInt;
    }
    if (type == "int") {
        return ScalarKind::Int;
    }
    throw std::runtime_error("Unsupported PLY property type: " + type);
}

size_t scalar_kind_size(ScalarKind kind) noexcept {
    using enum ScalarKind;
    switch (kind) {
    case Float:
    case UInt:
    case Int:
        return 4;
    case Double:
        return 8;
    case UChar:
    case Char:
        return 1;
    case UShort:
    case Short:
        return 2;
    }
    std::unreachable();
}

template<typename T>
    requires(std::integral<T> || std::floating_point<T>)
T decode_typed_scalar(const std::byte* src, ScalarKind kind, bool little) noexcept {
    using enum ScalarKind;
    switch (kind) {
    case Float:
        return static_cast<T>(decode_scalar<float>(src, little));
    case Double:
        return static_cast<T>(decode_scalar<double>(src, little));
    case UChar:
        return static_cast<T>(decode_scalar<uint8_t>(src, little));
    case Char:
        return static_cast<T>(decode_scalar<int8_t>(src, little));
    case UShort:
        return static_cast<T>(decode_scalar<uint16_t>(src, little));
    case Short:
        return static_cast<T>(decode_scalar<int16_t>(src, little));
    case UInt:
        return static_cast<T>(decode_scalar<uint32_t>(src, little));
    case Int:
        return static_cast<T>(decode_scalar<int32_t>(src, little));
    }
    std::unreachable();
}

inline constexpr std::array<std::string_view, 14> PLY_FIELDS {
    "x",
    "y",
    "z",
    "scale_0",
    "scale_1",
    "scale_2",
    "rot_1",
    "rot_2",
    "rot_3",
    "rot_0",
    "f_dc_0",
    "f_dc_1",
    "f_dc_2",
    "opacity",
};
inline constexpr std::array<std::string_view, 18> PLY_CHUNK_FIELDS {
    "min_x",
    "max_x",
    "min_y",
    "max_y",
    "min_z",
    "max_z",
    "min_scale_x",
    "max_scale_x",
    "min_scale_y",
    "max_scale_y",
    "min_scale_z",
    "max_scale_z",
    "min_r",
    "max_r",
    "min_g",
    "max_g",
    "min_b",
    "max_b",
};
inline constexpr std::array<std::string_view, 4> PLY_PACKED_FIELDS {
    "packed_position",
    "packed_rotation",
    "packed_scale",
    "packed_color",
};

struct PlyParallelPlan {
    size_t chunk_rows = splat::Splat::PAGE_ROWS;
    size_t workers = 1;
    size_t per_worker_bytes = 0;
    storage::ScopedReservation io_reservation;
};

PlyParallelPlan plan_ply_parallel(size_t count, size_t stride, size_t page_bytes) {
    PlyParallelPlan plan;
    const size_t pages = (count + splat::Splat::PAGE_ROWS - 1) / splat::Splat::PAGE_ROWS;
    const auto cache = storage::TieredCache::current();
    const bool constrained = cache && !cache->budget().is_unlimited();
    if (constrained) {
        plan.chunk_rows = splat::Splat::PAGE_ROWS;
    } else {
        plan.chunk_rows = std::max<size_t>(1, PLY_PARALLEL_CHUNK_BYTES / stride);
        if (plan.chunk_rows >= splat::Splat::PAGE_ROWS) {
            plan.chunk_rows = (plan.chunk_rows / splat::Splat::PAGE_ROWS) * splat::Splat::PAGE_ROWS;
        }
    }
    const size_t io_bytes = std::min(count, plan.chunk_rows) * stride;
    plan.per_worker_bytes = page_bytes + io_bytes;
    plan.workers = io_worker_count(pages, plan.per_worker_bytes);
    if (constrained) {
        const size_t budget_cap =
            std::clamp<size_t>(static_cast<size_t>(cache->budget().limit_bytes() / (128ULL << 20)), 2, 8);
        plan.workers = std::max<size_t>(1, std::min(plan.workers, budget_cap));
        plan.io_reservation =
            cache->budget().reserve_compute(static_cast<uint64_t>(plan.workers) * plan.chunk_rows * stride);
    }
    return plan;
}

VertexLayout build_vertex_layout(
    const Element& element, std::span<const int32_t> bindings, bool little, size_t attribute_count
) {
    VertexLayout layout;
    layout.little = little;
    layout.native_float =
        little == (std::endian::native == std::endian::little) &&
        std::ranges::all_of(element.properties, [](const auto& property) { return property.type == "float"; });
    layout.float_offsets.fill(MISSING_FLOAT_OFFSET);
    if (layout.native_float) {
        layout.stride = element.properties.size() * sizeof(float);
        for (size_t p = 0; p < bindings.size(); ++p) {
            if (bindings[p] >= 0 && static_cast<size_t>(bindings[p]) < attribute_count) {
                layout.float_offsets[static_cast<size_t>(bindings[p])] = p * sizeof(float);
            }
        }
        return layout;
    }
    layout.properties.reserve(element.properties.size());
    for (size_t p = 0; p < element.properties.size(); ++p) {
        const ScalarKind kind = parse_scalar_kind(element.properties[p].type);
        const size_t prop_size = scalar_kind_size(kind);
        if (bindings[p] >= 0 && static_cast<size_t>(bindings[p]) < attribute_count) {
            layout.properties.push_back({ kind, layout.stride, bindings[p] });
        }
        layout.stride += prop_size;
    }
    return layout;
}

void decode_vertex_slice(
    std::span<const std::byte> bytes, size_t first_row, size_t count, const VertexLayout& layout, splat::Splat& result
) {
    const size_t sh_count = result.sh_count();
    const uint32_t mask = splat::ColBase | (sh_count ? splat::ColSH : 0);
    const size_t global_end = first_row + count;
    for (size_t row = first_row; row < global_end;) {
        const size_t page = row >> splat::Splat::PAGE_SHIFT;
        const size_t local_begin = row & splat::Splat::PAGE_MASK;
        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, global_end - row);
        const bool full_page = local_begin == 0 && rows_in_page == result.page_row_count(page);
        auto chunk = result.pin_write_chunk(page, mask, full_page, storage::PinHint::Streaming);
        auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();

        if (layout.native_float) {
            auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z(), alphas = chunk.alpha();
            auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
            auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
            float* sh_rest = sh_count ? chunk.sh_rest().data() : nullptr;
            const auto& offsets = layout.float_offsets;

            for (size_t k = 0; k < rows_in_page; ++k) {
                const auto* src = bytes.data() + ((row - first_row) + k) * layout.stride;
                const auto value = [&](size_t column) {
                    float scalar;
                    std::memcpy(&scalar, src + offsets[column], sizeof(scalar));
                    return scalar;
                };
                const size_t l = local_begin + k;
                xs[l] = value(splat::X);
                ys[l] = value(splat::Y);
                zs[l] = value(splat::Z);
                sxs[l] = std::exp(value(splat::ScaleX));
                sys[l] = std::exp(value(splat::ScaleY));
                szs[l] = std::exp(value(splat::ScaleZ));
                rs[l] = value(splat::Red) * splat::SH_C0 + 0.5f;
                gs[l] = value(splat::Green) * splat::SH_C0 + 0.5f;
                bs[l] = value(splat::Blue) * splat::SH_C0 + 0.5f;
                Eigen::Quaternionf q;
                q.coeffs() << value(splat::QuatX), value(splat::QuatY), value(splat::QuatZ), value(splat::QuatW);
                q.normalize();
                qxs[l] = q.x();
                qys[l] = q.y();
                qzs[l] = q.z();
                qws[l] = q.w();
                alphas[l] = 1 / (1 + std::exp(-value(splat::Alpha)));
                if (sh_count) {
                    float* sh_out = sh_rest + l * sh_count;
                    for (size_t c = 0; c < sh_count; ++c) {
                        const size_t off = offsets[splat::ShOffset + c];
                        sh_out[c] = off != MISSING_FLOAT_OFFSET ? value(splat::ShOffset + c) : 0.0f;
                    }
                }
            }
        } else {
            if (sh_count && full_page) {
                std::fill_n(chunk.sh_rest().data() + local_begin * sh_count, rows_in_page * sh_count, 0.0f);
            }
            for (size_t k = 0; k < rows_in_page; ++k) {
                const auto* src = bytes.data() + ((row - first_row) + k) * layout.stride;
                const size_t local = local_begin + k;
                for (const auto& prop : layout.properties) {
                    float value = decode_typed_scalar<float>(src + prop.offset, prop.kind, layout.little);
                    const int32_t c = prop.column;
                    if (c >= splat::ScaleX && c <= splat::ScaleZ) {
                        value = std::exp(value);
                    } else if (c >= splat::Red && c <= splat::Blue) {
                        value = value * splat::SH_C0 + 0.5f;
                    } else if (c == splat::Alpha) {
                        value = 1 / (1 + std::exp(-value));
                    }
                    chunk.set_attribute(local, static_cast<size_t>(c), value);
                }
                Eigen::Quaternionf q;
                q.coeffs() << qxs[local], qys[local], qzs[local], qws[local];
                q.normalize();
                qxs[local] = q.x();
                qys[local] = q.y();
                qzs[local] = q.z();
                qws[local] = q.w();
            }
        }
        row += rows_in_page;
    }
}

void read_vertices_parallel(
    const std::filesystem::path& path, size_t vertex_offset, size_t vertex_count, const VertexLayout& layout,
    splat::Splat& result
) {
    const size_t sh_count = result.sh_count();
    const uint32_t mask = splat::ColBase | (sh_count ? splat::ColSH : 0);
    const size_t page_bytes = splat_chunk_bytes(mask, sh_count);
    const auto plan = plan_ply_parallel(vertex_count, layout.stride, page_bytes);

    parallel_rows(
        vertex_count,
        [&](size_t begin, size_t end) {
            FileStream stream(path, FileStream::Access::Read);
            Bytes buffer(std::min(end - begin, plan.chunk_rows) * layout.stride);
            for (size_t first = begin; first < end;) {
                const size_t count = std::min(plan.chunk_rows, end - first);
                const auto slice = std::span(buffer).first(count * layout.stride);
                stream.read_exact(vertex_offset + first * layout.stride, slice);
                decode_vertex_slice(slice, first, count, layout, result);
                first += count;
            }
        },
        plan.per_worker_bytes, plan.workers
    );
}

bool next_line(StreamReader& stream, std::string& line) {
    line.clear();
    for (;;) {
        const auto bytes = stream.read_some(1);
        if (bytes.empty()) {
            return false;
        }
        if (bytes[0] == std::byte { '\n' }) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            return true;
        }
        line.push_back(static_cast<char>(bytes[0]));
    }
}

Header read_header(StreamReader& header) {
    std::string line;
    next_line(header, line);
    if (line != "ply") {
        throw std::runtime_error("Invalid PLY magic");
    }
    Header result;
    auto& [little, compressed, elements] = result;
    bool terminated = false;
    while (next_line(header, line)) {
        if (line == "end_header") {
            terminated = true;
            break;
        }
        std::istringstream fields(line);
        std::string keyword;
        if (!(fields >> keyword)) {
            continue;
        }
        if (keyword == "format") {
            std::string format, version;
            if (!(fields >> format >> version) || version != "1.0" ||
                (format != "binary_little_endian" && format != "binary_big_endian")) {
                throw std::runtime_error("Unsupported PLY format");
            }
            little = format == "binary_little_endian";
        } else if (keyword == "element") {
            Element element;
            if (!(fields >> element.name >> element.count)) {
                throw std::runtime_error("Invalid PLY element declaration");
            }
            compressed |= element.name == "chunk";
            elements.push_back(std::move(element));
        } else if (keyword == "property") {
            Property property;
            if (elements.empty() || !(fields >> property.type >> property.name) || property.type == "list") {
                throw std::runtime_error("Unsupported PLY property");
            }
            elements.back().properties.push_back(std::move(property));
        }
    }
    if (!terminated) {
        throw std::runtime_error("Missing PLY header terminator");
    }
    return result;
}

splat::Splat read_ply(
    const Header& header, StreamReader& initial_reader, uint32_t max_sh_degree,
    const std::filesystem::path* file_path = nullptr, size_t total_file_size = 0
) {
    const auto& [little, compressed, elements] = header;
    size_t count = 0, sh_count = 0;
    for (const auto& element : elements) {
        if (element.name == "vertex") {
            count = element.count;
        }
        if (element.name == (compressed ? "sh" : "vertex")) {
            for (const auto& property : element.properties) {
                if (property.name.starts_with("f_rest_")) {
                    sh_count = std::max(sh_count, static_cast<size_t>(std::stoul(property.name.substr(7))) + 1);
                }
            }
        }
    }
    auto degree_it = std::ranges::find(splat::SH_COUNTS, sh_count);
    if (degree_it == splat::SH_COUNTS.end()) {
        throw std::runtime_error("Unsupported PLY ShCoefficients coefficient count");
    }
    splat::Splat result(count, std::min(max_sh_degree, static_cast<uint32_t>(degree_it - splat::SH_COUNTS.begin())));
    std::vector<std::array<float, 18>> chunks;
    std::optional<StreamReader> trailing_reader;
    StreamReader* active_reader = &initial_reader;
    for (size_t elem_idx = 0; elem_idx < elements.size(); ++elem_idx) {
        const auto& element = elements[elem_idx];
        auto& reader = *active_reader;
        if ((element.name == "vertex" || element.name == "sh") && element.count > result.size()) {
            throw std::runtime_error("PLY element count mismatch");
        }
        std::vector<int32_t> bindings;
        bindings.reserve(element.properties.size());
        for (const auto& property : element.properties) {
            int32_t column = -1;
            if (element.name == "chunk") {
                const auto found = std::ranges::find(PLY_CHUNK_FIELDS, property.name);
                column = found == PLY_CHUNK_FIELDS.end() ? -1 : static_cast<int32_t>(found - PLY_CHUNK_FIELDS.begin());
            } else if (compressed && element.name == "vertex") {
                const auto found = std::ranges::find(PLY_PACKED_FIELDS, property.name);
                column =
                    found == PLY_PACKED_FIELDS.end() ? -1 : static_cast<int32_t>(found - PLY_PACKED_FIELDS.begin());
            } else {
                const auto found = std::ranges::find(PLY_FIELDS, property.name);
                column = found == PLY_FIELDS.end() ? -1 : static_cast<int32_t>(found - PLY_FIELDS.begin());
                if (property.name.starts_with("f_rest_") && sh_count) {
                    const size_t original = std::stoul(property.name.substr(7));
                    column = static_cast<int32_t>(
                        splat::ShOffset + (original % (sh_count / 3)) * 3 + original / (sh_count / 3)
                    );
                }
            }
            bindings.push_back(column);
        }
        if (compressed && element.name == "chunk") {
            for (int32_t c = 0; c < static_cast<int32_t>(PLY_CHUNK_FIELDS.size()); ++c) {
                if (!std::ranges::contains(bindings, c)) {
                    throw std::runtime_error("Missing PLY chunk property: " + std::string(PLY_CHUNK_FIELDS[c]));
                }
            }
            chunks.reserve(chunks.size() + element.count);
        } else if (compressed && element.name == "vertex" && element.count && ((element.count - 1) >> 8) >= chunks.size()) {
            throw std::runtime_error("PLY chunk index out of range");
        } else if (!compressed && element.name == "vertex") {
            for (int32_t c = 0; c < 14; ++c) {
                if (!std::ranges::contains(bindings, c)) {
                    throw std::runtime_error("Missing PLY property: " + std::string(PLY_FIELDS[c]));
                }
            }
            if (!element.count) {
                continue;
            }
            const auto layout = build_vertex_layout(element, bindings, little, result.attribute_count());
            const size_t remaining = reader.remaining();
            if (layout.stride == 0 || element.count > remaining / layout.stride) {
                throw std::runtime_error("Truncated PLY vertex data or element count mismatch");
            }
            if (file_path && element.count > splat::Splat::PAGE_ROWS) {
                const size_t vertex_offset = total_file_size - remaining;
                const size_t vertex_bytes = element.count * layout.stride;
                if (vertex_offset > total_file_size || vertex_bytes > total_file_size - vertex_offset) {
                    throw std::runtime_error("Truncated PLY vertex data or element count mismatch");
                }
                read_vertices_parallel(*file_path, vertex_offset, element.count, layout, result);
                if (elem_idx + 1 < elements.size()) {
                    const size_t next_offset = vertex_offset + vertex_bytes;
                    auto tail_stream = std::make_shared<FileStream>(*file_path, FileStream::Access::Read);
                    tail_stream->seek(next_offset);
                    trailing_reader.emplace(
                        [tail_stream = std::move(tail_stream)](std::span<std::byte> target) {
                            return tail_stream->read(target);
                        },
                        PLY_HEADER_BUFFER_SIZE
                    );
                    active_reader = &*trailing_reader;
                }
                file_path = nullptr;
                continue;
            }
            for (size_t first = 0; first < element.count;) {
                const size_t batch = std::min(splat::Splat::PAGE_ROWS, element.count - first);
                const auto bytes = reader.take(batch * layout.stride);
                decode_vertex_slice(bytes, first, batch, layout, result);
                first += batch;
            }
            continue;
        }
        if (element.properties.empty()) {
            continue;
        }

        std::vector<ScalarKind> kinds;
        std::vector<size_t> prop_sizes;
        kinds.reserve(element.properties.size());
        prop_sizes.reserve(element.properties.size());
        for (const auto& property : element.properties) {
            const ScalarKind kind = parse_scalar_kind(property.type);
            kinds.push_back(kind);
            prop_sizes.push_back(scalar_kind_size(kind));
        }

        uint32_t elem_mask = splat::ColNone;
        if (element.name == "vertex") {
            elem_mask = splat::ColBase;
        } else if (element.name == "sh" && result.sh_count() > 0) {
            elem_mask = splat::ColSH;
        }
        size_t cached_page = std::numeric_limits<size_t>::max();
        splat::SplatChunkWriteView view;

        for (size_t i = 0; i < element.count; ++i) {
            size_t local = 0;
            if (elem_mask != splat::ColNone) {
                const size_t page = i >> splat::Splat::PAGE_SHIFT;
                local = i & splat::Splat::PAGE_MASK;
                if (page != cached_page) {
                    view = {};
                    view = result.pin_write_chunk(page, elem_mask, false, storage::PinHint::Streaming);
                    cached_page = page;
                }
            }
            std::array<uint32_t, 4> packed {};
            std::array<float, 18> chunk {};
            for (size_t p = 0; p < element.properties.size(); ++p) {
                const int32_t c = bindings[p];
                const auto raw = reader.take(prop_sizes[p]);
                if (compressed && element.name == "vertex") {
                    const auto value = decode_typed_scalar<uint32_t>(raw.data(), kinds[p], little);
                    if (c >= 0) {
                        packed[static_cast<size_t>(c)] = value;
                    }
                    continue;
                }
                float value = decode_typed_scalar<float>(raw.data(), kinds[p], little);
                if (element.name == "chunk") {
                    if (c >= 0) {
                        chunk[static_cast<size_t>(c)] = value;
                    }
                } else if (element.name == "sh" && c >= 0) {
                    value = value * 8 / 255 - 4;
                    if (elem_mask != splat::ColNone && static_cast<size_t>(c) >= splat::ShOffset &&
                        static_cast<size_t>(c) < result.attribute_count()) {
                        view.sh_row(local)[static_cast<size_t>(c) - splat::ShOffset] = value;
                    }
                }
            }
            if (element.name == "chunk") {
                chunks.push_back(chunk);
            } else if (compressed && element.name == "vertex") {
                const auto& limits = chunks[i >> 8];
                const auto mix = [&](size_t field, float t) {
                    return limits[field] + t * (limits[field + 1] - limits[field]);
                };
                for (size_t axis = 0; axis < 3; ++axis) {
                    const uint32_t shift = axis == 0 ? 21 : axis == 1 ? 11
                                                                      : 0;
                    const uint32_t mask = axis == 1 ? 1023 : 2047;
                    view.set_attribute(
                        local, splat::X + axis, mix(axis * 2, static_cast<float>((packed[0] >> shift) & mask) / mask)
                    );
                    view.set_attribute(
                        local, splat::ScaleX + axis,
                        std::exp(mix(6 + axis * 2, static_cast<float>((packed[2] >> shift) & mask) / mask))
                    );
                    view.set_attribute(
                        local, splat::Red + axis,
                        mix(12 + axis * 2, static_cast<float>((packed[3] >> (24 - 8 * axis)) & 255) / 255)
                    );
                }
                const float a =
                    (static_cast<float>((packed[1] >> 20) & 1023) / 1023 - 0.5f) * std::numbers::sqrt2_v<float>;
                const float b =
                    (static_cast<float>((packed[1] >> 10) & 1023) / 1023 - 0.5f) * std::numbers::sqrt2_v<float>;
                const float c =
                    (static_cast<float>(packed[1] & 1023) / 1023 - 0.5f) * std::numbers::sqrt2_v<float>;
                const float d = std::sqrt(std::max(0.0f, 1 - a * a - b * b - c * c));
                const auto order = packed[1] >> 30;
                view.quat_x()[local] = static_cast<float>(order == 0 ? a : order == 1 ? d
                                                                                      : b);
                view.quat_y()[local] = static_cast<float>(order <= 1 ? b : order == 2 ? d
                                                                                      : c);
                view.quat_z()[local] = static_cast<float>(order <= 2 ? c : d);
                view.quat_w()[local] = static_cast<float>(order == 0 ? d : a);
                view.alpha()[local] = static_cast<float>(packed[3] & 255) / 255;

                Eigen::Quaternionf q;
                q.coeffs() << view.quat_x()[local], view.quat_y()[local], view.quat_z()[local], view.quat_w()[local];
                q.normalize();
                view.quat_x()[local] = q.x();
                view.quat_y()[local] = q.y();
                view.quat_z()[local] = q.z();
                view.quat_w()[local] = q.w();
            }
        }
    }
    return result;
}

std::string build_ply_header(size_t count, size_t sh_count) {
    std::ostringstream header;
    header << "ply\nformat binary_little_endian 1.0\ncomment Generated by EGS\nelement vertex " << count << '\n';
    for (const auto& field : PLY_FIELDS) {
        header << "property float " << field << '\n';
    }
    for (size_t i = 0; i < sh_count; ++i) {
        header << "property float f_rest_" << i << '\n';
    }
    header << "end_header\n";
    return header.str();
}

void encode_ply_row(
    const splat::SplatChunkReadView& chunk, size_t local, size_t sh_count, std::byte* dst
) noexcept {
    encode_scalar(dst + 0 * 4, chunk.x()[local]);
    encode_scalar(dst + 1 * 4, chunk.y()[local]);
    encode_scalar(dst + 2 * 4, chunk.z()[local]);
    encode_scalar(dst + 3 * 4, std::log(chunk.scale_x()[local]));
    encode_scalar(dst + 4 * 4, std::log(chunk.scale_y()[local]));
    encode_scalar(dst + 5 * 4, std::log(chunk.scale_z()[local]));
    encode_scalar(dst + 6 * 4, chunk.quat_x()[local]);
    encode_scalar(dst + 7 * 4, chunk.quat_y()[local]);
    encode_scalar(dst + 8 * 4, chunk.quat_z()[local]);
    encode_scalar(dst + 9 * 4, chunk.quat_w()[local]);
    encode_scalar(dst + 10 * 4, (chunk.red()[local] - 0.5f) / splat::SH_C0);
    encode_scalar(dst + 11 * 4, (chunk.green()[local] - 0.5f) / splat::SH_C0);
    encode_scalar(dst + 12 * 4, (chunk.blue()[local] - 0.5f) / splat::SH_C0);
    const float alpha = chunk.alpha()[local];
    encode_scalar(
        dst + 13 * 4, alpha <= 0.0f ? -100.0f : (alpha >= 1.0f ? 100.0f : -std::log(1.0f / alpha - 1.0f))
    );
    if (sh_count) {
        const auto sh = chunk.sh_row(local);
        const size_t coefficients = sh_count / 3;
        for (size_t c = 0; c < sh_count; ++c) {
            encode_scalar(dst + (14 + c) * 4, sh[(c % coefficients) * 3 + c / coefficients]);
        }
    }
}

export class PlyFile final : public IFile {
public:
    std::string_view name() const noexcept override { return "PLY"; }
    uint32_t max_sh_degree() const noexcept override { return 4; }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
        StreamReader reader(path, PLY_HEADER_BUFFER_SIZE);
        const size_t total_file_size = reader.remaining();
        const auto header = read_header(reader);
        return read_ply(header, reader, max_sh_degree, &path, total_file_size);
    }

    void write(
        const std::filesystem::path& path, const splat::Splat& data, std::span<const uint32_t> indices
    ) const override {
        const RowOrder order(data, indices);
        const size_t sh_count = data.sh_count();
        const uint32_t mask = splat::ColBase | (sh_count ? splat::ColSH : 0);
        const auto pinned_chunks = order.empty() ? PinnedChunks {} : prepin_if_l1(data, mask);
        const auto text = build_ply_header(order.size(), sh_count);
        const size_t stride = data.attribute_count() * sizeof(float);
        const size_t batch_rows = std::min(order.size(), splat::Splat::PAGE_ROWS);
        Bytes buffer(batch_rows * stride);
        FileStream stream(path, FileStream::Access::Write);
        stream.write(std::as_bytes(std::span(text)));
        for (size_t first = 0; first < order.size(); first += splat::Splat::PAGE_ROWS) {
            const size_t count = std::min(splat::Splat::PAGE_ROWS, order.size() - first);
            for_each_indexed_range(
                data, pinned_chunks, order, first, count, mask, true,
                [&](size_t out_row, const splat::SplatChunkReadView& chunk, size_t local) {
                    encode_ply_row(chunk, local, sh_count, buffer.data() + (out_row - first) * stride);
                }
            );
            stream.write(std::span(buffer).first(count * stride));
        }
        stream.close();
    }
};
} // namespace splat_transform::io
