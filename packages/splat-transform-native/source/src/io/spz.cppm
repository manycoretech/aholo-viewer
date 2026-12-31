export module splat_transform.io.spz;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility.core;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.codec;
import splat_transform.io.core;
import splat_transform.io.stream_reader;

namespace splat_transform::io {
inline constexpr uint32_t SPZ_MAGIC = 0x5053474e;
inline constexpr float SPZ_COLOR_SCALE = splat::SH_C0 / 0.15f;

constexpr uint32_t spz_max_sh_degree(uint32_t version) noexcept { return version == 4 ? 4 : 3; }

constexpr uint32_t spz_field_column_mask(size_t field) noexcept {
    switch (field) {
    case 0:
    case 1:
        return splat::ColHot;
    case 2:
        return splat::ColColor;
    case 3:
    case 4:
        return splat::ColShape;
    default:
        return splat::ColSH;
    }
}

void read_attribute(
    StreamReader& input, splat::Splat& result, uint32_t degree, uint32_t version, uint32_t fractional_bits, size_t field
) {
    const size_t sh_count = splat::SH_COUNTS[degree];
    const std::array<size_t, 6> strides { version == 1 ? 6u : 9u, 1, 3, 3, version < 3 ? 3u : 4u, sh_count };
    if (!strides[field]) {
        return;
    }
    if (field == 5 && !result.sh_count()) {
        input.skip(result.size() * sh_count);
        return;
    }
    const float fraction = std::ldexp(1.0f, -static_cast<int32_t>(fractional_bits));
    const uint32_t mask = spz_field_column_mask(field);
    const size_t page_bytes = splat_chunk_bytes(mask, result.sh_count());
    const size_t retained_sh = result.sh_count();

    decode_records(
        input, result.size(), strides[field],
        [&](std::span<const std::byte> bytes, size_t first, size_t count) {
            ByteReader reader(bytes);
            const size_t end = first + count;
            for (size_t row = first; row < end;) {
                const size_t page = row >> splat::Splat::PAGE_SHIFT;
                const size_t local_begin = row & splat::Splat::PAGE_MASK;
                const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                const bool full_page =
                    (field == 2 || field == 5) && local_begin == 0 && rows_in_page == result.page_row_count(page);
                auto chunk = result.pin_write_chunk(page, mask, full_page, storage::PinHint::Streaming);
                if (field == 0) {
                    auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        const size_t l = local_begin + k;
                        std::array<float, 3> xyz {};
                        for (size_t axis = 0; axis < 3; ++axis) {
                            if (version == 1) {
                                xyz[axis] = from_half(reader.read<uint16_t>());
                            } else {
                                const auto value = reader.take(3);
                                const uint32_t bits = std::to_integer<uint32_t>(value[0]) |
                                                      (std::to_integer<uint32_t>(value[1]) << 8) |
                                                      (std::to_integer<uint32_t>(value[2]) << 16);
                                const int32_t scalar =
                                    static_cast<int32_t>(bits) - ((bits & 0x800000) ? 0x1000000 : 0);
                                xyz[axis] = static_cast<float>(scalar * fraction);
                            }
                        }
                        xs[l] = xyz[0];
                        ys[l] = xyz[1];
                        zs[l] = xyz[2];
                    }
                } else if (field == 1) {
                    auto alphas = chunk.alpha();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        alphas[local_begin + k] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                    }
                } else if (field == 2) {
                    auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        const size_t l = local_begin + k;
                        rs[l] = ((reader.read<uint8_t>() / 255.0f - 0.5f) * SPZ_COLOR_SCALE + 0.5f);
                        gs[l] = ((reader.read<uint8_t>() / 255.0f - 0.5f) * SPZ_COLOR_SCALE + 0.5f);
                        bs[l] = ((reader.read<uint8_t>() / 255.0f - 0.5f) * SPZ_COLOR_SCALE + 0.5f);
                    }
                } else if (field == 3) {
                    auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        const size_t l = local_begin + k;
                        sxs[l] = std::exp(reader.read<uint8_t>() / 16.0f - 10);
                        sys[l] = std::exp(reader.read<uint8_t>() / 16.0f - 10);
                        szs[l] = std::exp(reader.read<uint8_t>() / 16.0f - 10);
                    }
                } else if (field == 4) {
                    auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        Eigen::Quaternionf q;
                        auto& rotation = q.coeffs();
                        float sum = 0;
                        if (version < 3) {
                            for (size_t c = 0; c < 3; ++c) {
                                rotation[c] = reader.read<uint8_t>() / 127.5f - 1;
                                sum += rotation[c] * rotation[c];
                            }
                            rotation[3] = std::sqrt(std::max(0.0f, 1 - sum));
                        } else {
                            auto packed = reader.read<uint32_t>();
                            const auto largest = packed >> 30;
                            for (int32_t c = 3; c >= 0; --c) {
                                if (static_cast<uint32_t>(c) == largest) {
                                    continue;
                                }
                                const auto magnitude = packed & 0x1ff;
                                const auto sign = (packed >> 9) & 1;
                                packed >>= 10;
                                rotation[c] = (std::numbers::sqrt2_v<float> * 0.5f) *
                                              (static_cast<float>(magnitude) / 511) * (sign ? -1 : 1);
                                sum += rotation[c] * rotation[c];
                            }
                            rotation[largest] = std::sqrt(std::max(0.0f, 1 - sum));
                        }
                        q.normalize();
                        const size_t l = local_begin + k;
                        qxs[l] = rotation[0];
                        qys[l] = rotation[1];
                        qzs[l] = rotation[2];
                        qws[l] = rotation[3];
                    }
                } else {
                    float* sh_rest = chunk.sh_rest().data();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        float* sh_out = sh_rest + (local_begin + k) * retained_sh;
                        for (size_t c = 0; c < sh_count; ++c) {
                            const auto value = (static_cast<int32_t>(reader.read<uint8_t>()) - 128) / 128.0f;
                            if (c < retained_sh) {
                                sh_out[c] = value;
                            }
                        }
                    }
                }
                row += rows_in_page;
            }
        },
        page_bytes
    );
}

splat::Splat read_spz_stream(StreamReader& source, uint32_t max_sh_degree) {
    std::optional<StreamReader> decompressed;
    const auto signature = source.peek(2);
    if (signature[0] == std::byte { 0x1f } && signature[1] == std::byte { 0x8b }) {
        decompressed.emplace(gzip_reader(source));
    }
    auto& input = decompressed ? *decompressed : source;
    if (input.read<uint32_t>() != SPZ_MAGIC) {
        throw std::runtime_error("Invalid SPZ magic");
    }
    const auto version = input.read<uint32_t>();
    if (version < 1 || version > 4) {
        throw std::runtime_error("Invalid SPZ version");
    }
    const auto count = input.read<uint32_t>();
    const auto degree = input.read<uint8_t>();
    const auto fractional_bits = input.read<uint8_t>();
    input.read<uint8_t>();
    const auto streams = input.read<uint8_t>();
    if (fractional_bits > 30) {
        throw std::runtime_error("Invalid SPZ fractional bits");
    }
    splat::Splat result(count, retained_sh_degree(degree, max_sh_degree, spz_max_sh_degree(version)));
    if (version == 4) {
        const auto toc_offset = input.read<uint32_t>();
        if (toc_offset < 32 || streams != (degree ? 6 : 5)) {
            throw std::runtime_error("Invalid SPZ TOC");
        }
        input.skip(toc_offset - 20);
        const std::array<size_t, 6> expected {
            static_cast<size_t>(count) * 9,
            static_cast<size_t>(count),
            static_cast<size_t>(count) * 3,
            static_cast<size_t>(count) * 3,
            static_cast<size_t>(count) * 4,
            static_cast<size_t>(count) * splat::SH_COUNTS[degree],
        };
        std::array<size_t, 6> compressed_sizes {};
        for (size_t field = 0; field < streams; ++field) {
            const auto compressed = input.read<uint64_t>();
            if (input.read<uint64_t>() != expected[field]) {
                throw std::runtime_error("Invalid SPZ stream size");
            }
            compressed_sizes[field] = static_cast<size_t>(compressed);
        }
        for (size_t field = 0; field < streams; ++field) {
            auto attributes = zstd_reader(input, compressed_sizes[field]);
            read_attribute(attributes, result, degree, version, fractional_bits, field);
            attributes.require_end();
        }
    } else {
        for (size_t field = 0; field < 6; ++field) {
            read_attribute(input, result, degree, version, fractional_bits, field);
        }
    }
    input.require_end();
    return result;
}

class SpzWriter {
public:
    SpzWriter(
        const splat::Splat& data, std::span<const uint32_t> indices, int32_t version, int32_t level,
        const ShBits& sh_bits, bool compressed
    )
        : data_(data), order_(data, indices), version_(version), level_(level), compressed_(compressed),
          sh_steps_(codec::sh_quantization_steps(sh_bits)) {
        if (this->order_.size() > std::numeric_limits<uint32_t>::max()) {
            throw std::runtime_error("Too many SPZ points");
        }
        const auto degree = std::min(data.sh_degree, spz_max_sh_degree(version));
        this->strides_.back() = splat::SH_COUNTS[degree];
        for (size_t field = 0; field < this->strides_.size(); ++field) {
            this->offsets_[field + 1] = this->offsets_[field] + this->order_.size() * this->strides_[field];
        }

        if (!this->order_.empty()) {
            const uint32_t pin_mask = splat::ColBase | (degree > 0 ? splat::ColSH : 0);
            this->pinned_chunks_ = prepin_if_l1(data, pin_mask);
        }

        float max_abs = 0.0f;
        if (!this->order_.empty()) {
            const auto scan_range = [&](size_t begin, size_t end) -> float {
                float local_max = 0.0f;
                for_each_indexed_range(
                    data, this->pinned_chunks_, this->order_, begin, end - begin, splat::ColHot, false,
                    [&](size_t, const splat::SplatChunkReadView& chunk, size_t local) {
                        const float ax = std::abs(chunk.x()[local]);
                        const float ay = std::abs(chunk.y()[local]);
                        const float az = std::abs(chunk.z()[local]);
                        if (std::isfinite(ax) && ax > local_max) {
                            local_max = ax;
                        }
                        if (std::isfinite(ay) && ay > local_max) {
                            local_max = ay;
                        }
                        if (std::isfinite(az) && az > local_max) {
                            local_max = az;
                        }
                    }
                );
                return local_max;
            };
            if (this->order_.size() > splat::Splat::PAGE_ROWS &&
                (!this->pinned_chunks_.empty() || this->order_.identity())) {
                const size_t pages = (this->order_.size() + splat::Splat::PAGE_ROWS - 1) / splat::Splat::PAGE_ROWS;
                std::vector<float> partial_max(pages, 0.0f);
                const size_t page_bytes =
                    this->pinned_chunks_.empty() ? splat_chunk_bytes(splat::ColHot, 0) : size_t { 0 };
                parallel_rows(
                    this->order_.size(),
                    [&](size_t begin, size_t end) {
                        partial_max[begin >> splat::Splat::PAGE_SHIFT] = scan_range(begin, end);
                    },
                    page_bytes
                );
                max_abs = std::ranges::max(partial_max);
            } else {
                max_abs = scan_range(0, this->order_.size());
            }
        }
        uint8_t fractional_bits = 12;
        while (fractional_bits > 0 &&
               static_cast<double>(max_abs) * static_cast<double>(std::ldexp(1.0f, fractional_bits)) > 8388600.0) {
            --fractional_bits;
        }
        this->fractional_bits_ = fractional_bits;
        this->position_scale_ = std::ldexp(1.0f, static_cast<int32_t>(fractional_bits));

        append(this->header_, SPZ_MAGIC);
        append(this->header_, static_cast<uint32_t>(version));
        append(this->header_, static_cast<uint32_t>(this->order_.size()));
        this->header_.push_back(static_cast<std::byte>(degree));
        this->header_.push_back(static_cast<std::byte>(fractional_bits));
        this->header_.push_back(std::byte { 1 });
        this->header_.push_back(static_cast<std::byte>(version == 4 ? (degree ? 6 : 5) : 0));
    }

    void write(FileStream& output) const {
        if (this->version_ == 3) {
            const auto size = this->header_.size() + this->offsets_.back();
            const auto read = [&](size_t offset, std::span<std::byte> bytes) {
                if (offset < this->header_.size()) {
                    const size_t count = std::min(bytes.size(), this->header_.size() - offset);
                    std::copy_n(this->header_.data() + offset, count, bytes.data());
                    offset += count;
                    bytes = bytes.subspan(count);
                }
                if (!bytes.empty()) {
                    this->encode(offset - this->header_.size(), bytes, false);
                }
            };
            if (this->compressed_) {
                codec::gzip_stream(
                    size, read, [&](std::span<const std::byte> bytes) { output.write(bytes); }, this->level_
                );
            } else {
                Bytes bytes(std::min(size, static_cast<size_t>(8 * 1024 * 1024)));
                for (size_t offset = 0; offset < size;) {
                    const size_t count = std::min(bytes.size(), size - offset);
                    read(offset, std::span(bytes).first(count));
                    output.write(std::span(bytes).first(count));
                    offset += count;
                }
            }
            return;
        }
        const size_t streams = this->strides_.back() ? 6 : 5;
        auto header = this->header_;
        append(header, static_cast<uint32_t>(32));
        header.resize(32 + streams * 16, std::byte {});
        output.write(header);
        size_t position = header.size();
        Bytes toc;
        for (size_t field = 0; field < streams; ++field) {
            const auto size = this->offsets_[field + 1] - this->offsets_[field];
            const size_t start = position;
            const auto read = [&](size_t offset, std::span<std::byte> bytes) {
                this->encode(this->offsets_[field] + offset, bytes, true);
            };
            const auto write_chunk = [&](std::span<const std::byte> bytes) {
                output.write(bytes);
                position += bytes.size();
            };
            codec::zstd_stream(size, read, write_chunk, this->level_);
            append(toc, static_cast<uint64_t>(position - start));
            append(toc, static_cast<uint64_t>(size));
        }
        // Each frame is already on disk; only the small directory needs a patch.
        output.seek(32);
        output.write(toc);
        output.seek(position);
    }

private:
    void encode_row(
        size_t field, size_t stride, const splat::SplatChunkReadView& chunk, size_t local, std::byte* output
    ) const noexcept {
        if (field == 0) {
            const std::array<float, 3> xyz { chunk.x()[local], chunk.y()[local], chunk.z()[local] };
            for (size_t c = 0; c < 3; ++c) {
                const auto value = static_cast<uint32_t>(static_cast<int32_t>(
                    std::clamp(xyz[c] * this->position_scale_, -8388607.0f, 8388607.0f)
                ));
                output[c * 3] = static_cast<std::byte>(value & 255);
                output[c * 3 + 1] = static_cast<std::byte>((value >> 8) & 255);
                output[c * 3 + 2] = static_cast<std::byte>((value >> 16) & 255);
            }
        } else if (field == 1) {
            output[0] = codec::quantize_byte(chunk.alpha()[local] * 255);
        } else if (field == 2) {
            const std::array<float, 3> rgb { chunk.red()[local], chunk.green()[local], chunk.blue()[local] };
            for (size_t c = 0; c < 3; ++c) {
                output[c] = codec::quantize_byte(((rgb[c] - 0.5f) / SPZ_COLOR_SCALE + 0.5f) * 255);
            }
        } else if (field == 3) {
            const std::array<float, 3> scales {
                chunk.scale_x()[local],
                chunk.scale_y()[local],
                chunk.scale_z()[local],
            };
            for (size_t c = 0; c < 3; ++c) {
                output[c] = codec::quantize_byte((std::log(scales[c]) + 10) * 16);
            }
        } else if (field == 4) {
            const std::array<float, 4> rotation {
                chunk.quat_x()[local],
                chunk.quat_y()[local],
                chunk.quat_z()[local],
                chunk.quat_w()[local],
            };
            uint32_t largest = 0;
            for (uint32_t c = 1; c < 4; ++c) {
                if (std::abs(rotation[c]) > std::abs(rotation[largest])) {
                    largest = c;
                }
            }
            uint32_t packed = largest;
            for (uint32_t c = 0; c < 4; ++c) {
                if (c == largest) {
                    continue;
                }
                const uint32_t sign = (rotation[c] < 0) != (rotation[largest] < 0);
                const auto magnitude = static_cast<uint32_t>(
                    std::floor(511 * (std::abs(rotation[c]) / (std::numbers::sqrt2_v<float> * 0.5f)) + 0.5f)
                );
                packed = (packed << 10) | (sign << 9) | magnitude;
            }
            for (size_t c = 0; c < 4; ++c) {
                output[c] = static_cast<std::byte>(packed >> (8 * c));
            }
        } else {
            const auto sh = chunk.sh_row(local);
            for (size_t c = 0; c < stride; ++c) {
                output[c] = codec::quantize_sh(sh[c], this->sh_steps_[c / 3]);
            }
        }
    }

    void encode_rows(size_t field, size_t first, size_t count, std::byte* output, bool parallel) const {
        const size_t stride = this->strides_[field];
        for_each_indexed_range(
            this->data_, this->pinned_chunks_, this->order_, first, count, spz_field_column_mask(field), parallel,
            [&](size_t out_row, const splat::SplatChunkReadView& chunk, size_t local) {
                this->encode_row(field, stride, chunk, local, output + (out_row - first) * stride);
            }
        );
    }

    void encode_field(size_t field, size_t offset, std::span<std::byte> bytes, bool parallel) const {
        const size_t stride = this->strides_[field];
        size_t first = offset / stride;
        const size_t skip = offset % stride;
        std::array<std::byte, splat::SH_COUNTS.back()> partial;
        if (skip) {
            this->encode_rows(field, first++, 1, partial.data(), false);
            const size_t count = std::min(bytes.size(), stride - skip);
            std::copy_n(partial.data() + skip, count, bytes.data());
            bytes = bytes.subspan(count);
        }
        const size_t rows = bytes.size() / stride;
        if (rows) {
            this->encode_rows(field, first, rows, bytes.data(), parallel);
            first += rows;
            bytes = bytes.subspan(rows * stride);
        }
        if (!bytes.empty()) {
            this->encode_rows(field, first, 1, partial.data(), false);
            std::copy_n(partial.data(), bytes.size(), bytes.data());
        }
    }

    void encode(size_t offset, std::span<std::byte> bytes, bool parallel) const {
        while (!bytes.empty()) {
            const size_t field =
                static_cast<size_t>(std::ranges::upper_bound(this->offsets_, offset) - this->offsets_.begin()) - 1;
            const size_t count = std::min(bytes.size(), this->offsets_[field + 1] - offset);
            this->encode_field(field, offset - this->offsets_[field], bytes.first(count), parallel);
            offset += count;
            bytes = bytes.subspan(count);
        }
    }

    const splat::Splat& data_;
    RowOrder order_;
    int32_t version_, level_;
    bool compressed_ = true;
    uint8_t fractional_bits_ = 12;
    float position_scale_ = 4096.0f;
    std::array<float, 24> sh_steps_;
    std::array<size_t, 6> strides_ { 9, 1, 3, 3, 4, 0 };
    std::array<size_t, 7> offsets_ {};
    Bytes header_;
    PinnedChunks pinned_chunks_;
};

export class SpzFile final : public IFile {
public:
    explicit SpzFile(
        int32_t version = 3, int32_t compression_level = 6, ShBits sh_bits = FileOptions::default_sh_bits,
        bool compressed = true
    )
        : version_(version == 4 ? 4 : 3), compression_level_(compression_level), sh_bits_(clamp_sh_bits(sh_bits)),
          compressed_(compressed) {}

    std::string_view name() const noexcept override { return "SPZ"; }
    uint32_t max_sh_degree() const noexcept override { return spz_max_sh_degree(this->version_); }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
        StreamReader reader(path);
        return read_spz_stream(reader, max_sh_degree);
    }

    void write(
        const std::filesystem::path& path, const splat::Splat& data, std::span<const uint32_t> indices
    ) const override {
        SpzWriter writer(data, indices, this->version_, this->compression_level_, this->sh_bits_, this->compressed_);
        FileStream output(path, FileStream::Access::Write);
        writer.write(output);
        output.close();
    }

private:
    int32_t version_;
    int32_t compression_level_;
    ShBits sh_bits_;
    bool compressed_;
};
} // namespace splat_transform::io
