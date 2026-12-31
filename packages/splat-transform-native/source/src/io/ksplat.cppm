export module splat_transform.io.ksplat;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility.core;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io.core;

namespace splat_transform::io {
inline constexpr std::array<size_t, 45> KSPLAT_SH_INDEX {
    0,
    3,
    6,
    1,
    4,
    7,
    2,
    5,
    8,
    9,
    14,
    19,
    10,
    15,
    20,
    11,
    16,
    21,
    12,
    17,
    22,
    13,
    18,
    23,
    24,
    31,
    38,
    25,
    32,
    39,
    26,
    33,
    40,
    27,
    34,
    41,
    28,
    35,
    42,
    29,
    36,
    43,
    30,
    37,
    44,
};

splat::Splat read_ksplat_source(FileStream& stream, uint32_t max_sh_degree, uint32_t format_max_sh) {
    const size_t total_size = stream.size();
    if (total_size < 4096) {
        throw std::runtime_error("Invalid binary offset");
    }
    Bytes main_header(4096);
    stream.read_exact(0, main_header);
    const ByteReader input(main_header);
    if (input.read_at<uint8_t>(0) != 0 || input.read_at<uint8_t>(1) < 1) {
        throw std::runtime_error("Unsupported KSPLAT version");
    }
    const auto section_count = input.read_at<uint32_t>(4);
    const auto count = input.read_at<uint32_t>(16);
    const auto compression = input.read_at<uint16_t>(20);
    if (compression > 2) {
        throw std::runtime_error("Invalid KSPLAT compression");
    }
    float sh_min = input.read_at<float>(36), sh_max = input.read_at<float>(40);
    if (sh_min == 0) {
        sh_min = -1.5f;
    }
    if (sh_max == 0) {
        sh_max = 1.5f;
    }
    if (static_cast<size_t>(section_count) > (total_size - 4096) / 1024) {
        throw std::runtime_error("Invalid binary offset");
    }
    const size_t section_headers_bytes = static_cast<size_t>(section_count) * 1024;
    Bytes section_headers(section_headers_bytes);
    if (section_headers_bytes) {
        stream.read_exact(4096, section_headers);
    }
    uint32_t degree = 0;
    const ByteReader sections_reader(section_headers);
    for (size_t s = 0; s < section_count; ++s) {
        degree = std::max(degree, static_cast<uint32_t>(sections_reader.read_at<uint16_t>(s * 1024 + 40)));
    }
    splat::Splat result(count, retained_sh_degree(degree, max_sh_degree, format_max_sh));
    const size_t retained_sh = result.sh_count();
    const uint32_t write_mask = splat::ColBase | (retained_sh ? splat::ColSH : 0);

    size_t section_base = 4096 + section_headers_bytes;
    size_t output = 0;
    size_t cached_page = std::numeric_limits<size_t>::max();
    splat::SplatChunkWriteView chunk;
    Bytes batch_buffer;

    for (size_t s = 0; s < section_count; ++s) {
        const ByteReader header(std::span(section_headers).subspan(s * 1024, 1024));
        const auto n = header.read_at<uint32_t>(0), capacity = header.read_at<uint32_t>(4);
        const auto bucket_size = header.read_at<uint32_t>(8), bucket_count = header.read_at<uint32_t>(12);
        const auto block_size = header.read_at<float>(16);
        const auto bucket_storage = header.read_at<uint16_t>(20);
        auto range = header.read_at<uint32_t>(24);
        if (!range) {
            range = compression == 0 ? 1 : 32767;
        }
        const auto full_count = header.read_at<uint32_t>(32), partial_count = header.read_at<uint32_t>(36);
        const auto section_degree = header.read_at<uint16_t>(40);
        if (section_degree > format_max_sh) {
            throw std::runtime_error("Unsupported SH degree");
        }
        const size_t sh_count = splat::SH_COUNTS[section_degree];
        const size_t scalar_bytes = compression == 0 ? 4 : 2;
        const size_t sh_bytes = compression == 0 ? 4 : compression == 1 ? 2
                                                                        : 1;
        const size_t stride = scalar_bytes * 10 + 4 + sh_count * sh_bytes;
        const size_t partial_bytes = static_cast<size_t>(partial_count) * 4;
        const size_t bucket_base = section_base + partial_bytes;
        const size_t data_base = bucket_base + static_cast<size_t>(bucket_storage) * bucket_count;
        if (n > count - output) {
            throw std::runtime_error("KSPLAT count mismatch");
        }
        if (data_base > total_size || n > (total_size - data_base) / stride) {
            throw std::runtime_error("Truncated KSPLAT record");
        }

        Bytes partial_lengths_bytes;
        if (compression && partial_count > 0) {
            if (section_base > total_size || partial_bytes > total_size - section_base) {
                throw std::runtime_error("Invalid binary offset");
            }
            partial_lengths_bytes.resize(partial_bytes);
            stream.read_exact(section_base, partial_lengths_bytes);
        }
        const ByteReader partial_lengths(partial_lengths_bytes);

        Bytes bucket_centers_bytes;
        if (compression && bucket_count > 0 && n > 0) {
            const size_t needed_buckets = static_cast<size_t>(bucket_count) * 12;
            if (bucket_base > total_size || needed_buckets > total_size - bucket_base) {
                throw std::runtime_error("Invalid binary offset");
            }
            bucket_centers_bytes.resize(needed_buckets);
            stream.read_exact(bucket_base, bucket_centers_bytes);
        }
        const ByteReader bucket_centers(bucket_centers_bytes);

        constexpr size_t BATCH_BYTES = 8 * 1024 * 1024;
        const size_t batch_rows = std::max<size_t>(1, BATCH_BYTES / stride);
        batch_buffer.resize(std::min<size_t>(n, batch_rows) * stride);

        size_t partial = full_count;
        size_t partial_start = static_cast<size_t>(full_count) * bucket_size;
        const size_t copy_sh = std::min(sh_count, retained_sh);

        for (size_t batch_start = 0; batch_start < n; batch_start += batch_rows) {
            const size_t rows = std::min<size_t>(batch_rows, n - batch_start);
            const auto slice = std::span(batch_buffer).first(rows * stride);
            stream.read_exact(data_base + batch_start * stride, slice);

            for (size_t r = 0; r < rows; ++r, ++output) {
                const size_t i = batch_start + r;
                size_t bucket = 0;
                if (compression) {
                    if (i < static_cast<size_t>(full_count) * bucket_size) {
                        bucket = i / bucket_size;
                    } else {
                        while (partial < static_cast<size_t>(full_count) + partial_count) {
                            const auto length = partial_lengths.read_at<uint32_t>((partial - full_count) * 4);
                            if (i < partial_start + length) {
                                break;
                            }
                            ++partial;
                            partial_start += length;
                        }
                        bucket = partial;
                        if (bucket >= bucket_count) {
                            throw std::runtime_error("Invalid KSPLAT bucket index");
                        }
                    }
                }
                const size_t page = output >> splat::Splat::PAGE_SHIFT;
                const size_t local = output & splat::Splat::PAGE_MASK;
                if (page != cached_page) {
                    chunk = {};
                    chunk = result.pin_write_chunk(page, write_mask, false, storage::PinHint::Streaming);
                    cached_page = page;
                }

                ByteReader reader(slice.subspan(r * stride, stride));
                std::array<float, 3> xyz {};
                for (size_t axis = 0; axis < 3; ++axis) {
                    xyz[axis] =
                        compression == 0
                            ? reader.read<float>()
                            : static_cast<float>(
                                  (static_cast<float>(reader.read<uint16_t>()) - range) * block_size / 2 / range +
                                  bucket_centers.read_at<float>((bucket * 3 + axis) * 4)
                              );
                }
                chunk.x()[local] = xyz[0];
                chunk.y()[local] = xyz[1];
                chunk.z()[local] = xyz[2];

                chunk.scale_x()[local] = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());
                chunk.scale_y()[local] = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());
                chunk.scale_z()[local] = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());

                const float qw = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());
                const float qx = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());
                const float qy = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());
                const float qz = compression == 0 ? reader.read<float>() : from_half(reader.read<uint16_t>());
                Eigen::Quaternionf q(qw, qx, qy, qz);
                q.normalize();
                chunk.quat_x()[local] = q.x();
                chunk.quat_y()[local] = q.y();
                chunk.quat_z()[local] = q.z();
                chunk.quat_w()[local] = q.w();

                chunk.red()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                chunk.green()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                chunk.blue()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                chunk.alpha()[local] = static_cast<float>(reader.read<uint8_t>() / 255.0f);

                const ByteReader sh(reader.take(sh_count * sh_bytes));
                if (copy_sh > 0) {
                    auto sh_row = chunk.sh_row(local);
                    for (size_t c = 0; c < copy_sh; ++c) {
                        sh_row[c] =
                            compression == 0   ? sh.read_at<float>(KSPLAT_SH_INDEX[c] * 4)
                            : compression == 1 ? from_half(sh.read_at<uint16_t>(KSPLAT_SH_INDEX[c] * 2))
                                               : (sh_min + sh.read_at<uint8_t>(KSPLAT_SH_INDEX[c]) / 255.0f * (sh_max - sh_min));
                    }
                }
            }
        }
        section_base = data_base + stride * capacity;
    }
    if (output != count) {
        throw std::runtime_error("KSPLAT section count mismatch");
    }
    return result;
}

export class KsplatFile final : public IFile {
public:
    std::string_view name() const noexcept override { return "KSPLAT"; }
    uint32_t max_sh_degree() const noexcept override { return 3; }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
        FileStream stream(path, FileStream::Access::Read);
        return read_ksplat_source(stream, max_sh_degree, this->max_sh_degree());
    }
};
} // namespace splat_transform::io
