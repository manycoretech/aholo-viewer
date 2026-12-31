export module splat_transform.io.lcc;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility.core;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io.core;
import splat_transform.io.resource;

namespace splat_transform::io {
struct LccBlock {
    size_t start;
    size_t points;
    size_t dst_offset;
};

void decode_lcc_base_batch(
    std::span<const std::byte> data_slice, size_t dst_start, size_t count, const std::array<float, 3>& scale_min,
    const std::array<float, 3>& scale_max, splat::Splat& result, size_t& cached_page, splat::SplatChunkWriteView& chunk
) {
    for (size_t i = 0; i < count; ++i) {
        const size_t output = dst_start + i;
        const size_t page = output >> splat::Splat::PAGE_SHIFT;
        const size_t local = output & splat::Splat::PAGE_MASK;
        if (page != cached_page) {
            chunk = {};
            chunk = result.pin_write_chunk(page, splat::ColBase, false, storage::PinHint::Streaming);
            cached_page = page;
        }
        ByteReader reader(data_slice.subspan(i * 32, 32));
        chunk.x()[local] = reader.read<float>();
        chunk.y()[local] = reader.read<float>();
        chunk.z()[local] = reader.read<float>();
        chunk.red()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
        chunk.green()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
        chunk.blue()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
        chunk.alpha()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
        for (size_t c = 0; c < 3; ++c) {
            const float t = reader.read<uint16_t>() / 65535.0f;
            const float s = (1 - t) * scale_min[c] + t * scale_max[c];
            if (c == 0) {
                chunk.scale_x()[local] = s;
            } else if (c == 1) {
                chunk.scale_y()[local] = s;
            } else {
                chunk.scale_z()[local] = s;
            }
        }
        auto packed = reader.read<uint32_t>();
        const auto largest = packed >> 30;
        std::array<float, 4> q {};
        float sum = 0;
        for (size_t c = 0, src = 0; c < 4; ++c) {
            if (c == largest) {
                continue;
            }
            q[c] = ((packed >> (10 * src++)) & 1023) / 1023.0f * std::numbers::sqrt2_v<float> -
                   (std::numbers::sqrt2_v<float> * 0.5f);
            sum += q[c] * q[c];
        }
        q[largest] = std::sqrt(std::max(0.0f, 1 - sum));
        Eigen::Quaternionf rot(q[3], q[0], q[1], q[2]);
        rot.normalize();
        chunk.quat_x()[local] = rot.x();
        chunk.quat_y()[local] = rot.y();
        chunk.quat_z()[local] = rot.z();
        chunk.quat_w()[local] = rot.w();
    }
}

void decode_lcc_sh_batch(
    std::span<const std::byte> sh_slice, size_t dst_start, size_t count, size_t sh_coefficients,
    const std::array<float, 3>& sh_min, const std::array<float, 3>& sh_max, splat::Splat& result,
    size_t& cached_page, splat::SplatChunkWriteView& chunk
) {
    for (size_t i = 0; i < count; ++i) {
        const size_t output = dst_start + i;
        const size_t page = output >> splat::Splat::PAGE_SHIFT;
        const size_t local = output & splat::Splat::PAGE_MASK;
        if (page != cached_page) {
            chunk = {};
            chunk = result.pin_write_chunk(page, splat::ColSH, false, storage::PinHint::Streaming);
            cached_page = page;
        }
        auto sh_row = chunk.sh_row(local);
        const std::byte* sh_ptr = sh_slice.data() + i * 64;
        for (size_t coefficient = 0; coefficient < sh_coefficients; ++coefficient) {
            const auto packed_sh = decode_scalar<uint32_t>(sh_ptr + coefficient * 4);
            const std::array<float, 3> v {
                (packed_sh & 2047) / 2047.0f,
                ((packed_sh >> 11) & 1023) / 1023.0f,
                ((packed_sh >> 21) & 2047) / 2047.0f,
            };
            for (size_t c = 0; c < 3; ++c) {
                sh_row[coefficient * 3 + c] = (1 - v[c]) * sh_min[c] + v[c] * sh_max[c];
            }
        }
    }
}

template<std::invocable<std::span<const std::byte>, size_t, size_t> DecodeBatch>
void stream_lcc_file_pass(
    const Resources& resources, const std::string& name, const std::string& resolved, size_t bytes_per_point,
    size_t offset_scale, std::span<const LccBlock> blocks, DecodeBatch&& decode_batch
) {
    constexpr size_t BATCH_POINTS = splat::Splat::PAGE_ROWS;
    auto validate = [&](size_t total_size) {
        for (const auto& block : blocks) {
            if (block.start > total_size / offset_scale ||
                block.points > (total_size - block.start * offset_scale) / bytes_per_point) {
                throw std::runtime_error(offset_scale == 1 ? "Truncated LCC record" : "Invalid binary offset");
            }
        }
    };

    Bytes buffer;
    if (resources.is_archive()) {
        auto entry = resources.open_archive_entry(name);
        validate(entry.size());
        size_t cursor = 0;
        for (const auto& block : blocks) {
            const size_t base = block.start * offset_scale;
            if (base < cursor) {
                throw std::runtime_error("Overlapping LCC archive blocks");
            }
            entry.skip(base - cursor);
            cursor = base;
            for (size_t i = 0; i < block.points; i += BATCH_POINTS) {
                const size_t batch = std::min<size_t>(BATCH_POINTS, block.points - i);
                buffer.resize(batch * bytes_per_point);
                entry.read_exact(buffer);
                cursor += buffer.size();
                decode_batch(buffer, block.dst_offset + i, batch);
            }
        }
        return;
    }

    if (!resolved.starts_with("http://") && !resolved.starts_with("https://")) {
        FileStream stream(utf8_path(resolved), FileStream::Access::Read);
        validate(stream.size());
        for (const auto& block : blocks) {
            const size_t base = block.start * offset_scale;
            for (size_t i = 0; i < block.points; i += BATCH_POINTS) {
                const size_t batch = std::min<size_t>(BATCH_POINTS, block.points - i);
                buffer.resize(batch * bytes_per_point);
                stream.read_exact(base + i * bytes_per_point, buffer);
                decode_batch(buffer, block.dst_offset + i, batch);
            }
        }
        return;
    }

    const auto bytes = resources.read(name);
    validate(bytes.size());
    for (const auto& block : blocks) {
        decode_batch(
            std::span(bytes).subspan(block.start * offset_scale, block.points * bytes_per_point), block.dst_offset,
            block.points
        );
    }
}

splat::Splat read_lcc_resources(const Resources& resources, uint32_t max_sh_degree, uint32_t format_max_sh) {
    const auto& meta = resources.meta;
    const auto index = resources.read("index.bin");
    const std::string data_resolved = resources.resolve("data.bin");
    const auto sh_resolved = resources.try_resolve("shcoef.bin");
    const bool has_sh = sh_resolved.has_value();

    const ByteReader index_reader(index);
    splat::Splat result(
        meta.at("splats").at(0).get<size_t>(), std::min(has_sh ? format_max_sh : 0u, max_sh_degree)
    );
    Json attributes = Json::object();
    for (const auto& attr : meta.at("attributes")) {
        attributes[attr.at("name").get<std::string>()] = attr;
    }
    const size_t levels = meta.at("totalLevel").get<size_t>();
    if (!levels) {
        throw std::runtime_error("Invalid LCC level count");
    }
    const size_t sh_coefficients = result.sh_count() / 3;
    std::array<float, 3> scale_min {}, scale_max {}, sh_min {}, sh_max {};
    if (result.size()) {
        const auto& scale = attributes.at("scale");
        scale_min = scale.at("min").get<std::array<float, 3>>();
        scale_max = scale.at("max").get<std::array<float, 3>>();
        if (sh_coefficients) {
            const auto& sh_attr = attributes.at("shcoef");
            sh_min = sh_attr.at("min").get<std::array<float, 3>>();
            sh_max = sh_attr.at("max").get<std::array<float, 3>>();
        }
    }

    const size_t stride = 4 + 16 * levels;
    std::vector<LccBlock> blocks;
    size_t output = 0;
    for (size_t offset = 0; offset + stride <= index.size(); offset += stride) {
        const auto points = index_reader.read_at<uint32_t>(offset + 4);
        const auto start = index_reader.read_at<uint64_t>(offset + 8);
        if (points > result.size() - output) {
            throw std::runtime_error("LCC point count mismatch");
        }
        if (points > 0) {
            blocks.push_back({ static_cast<size_t>(start), points, output });
            output += points;
        }
    }
    if (output != result.size()) {
        throw std::runtime_error("LCC index count mismatch");
    }
    if (blocks.empty()) {
        return result;
    }

    std::ranges::stable_sort(blocks, {}, &LccBlock::start);
    {
        size_t cached_page = std::numeric_limits<size_t>::max();
        splat::SplatChunkWriteView chunk;
        stream_lcc_file_pass(
            resources, "data.bin", data_resolved, 32, 1, blocks,
            [&](std::span<const std::byte> slice, size_t dst_start, size_t count) {
                decode_lcc_base_batch(slice, dst_start, count, scale_min, scale_max, result, cached_page, chunk);
            }
        );
    }
    if (has_sh && sh_coefficients) {
        size_t cached_page = std::numeric_limits<size_t>::max();
        splat::SplatChunkWriteView chunk;
        stream_lcc_file_pass(
            resources, "shcoef.bin", *sh_resolved, 64, 2, blocks,
            [&](std::span<const std::byte> slice, size_t dst_start, size_t count) {
                decode_lcc_sh_batch(slice, dst_start, count, sh_coefficients, sh_min, sh_max, result, cached_page, chunk);
            }
        );
    }
    return result;
}

export class LccFile final : public IFile {
public:
    std::string_view name() const noexcept override { return "LCC"; }
    uint32_t max_sh_degree() const noexcept override { return 3; }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
        Resources resources(path, ".lcc");
        return read_lcc_resources(resources, max_sh_degree, this->max_sh_degree());
    }
};
} // namespace splat_transform::io
