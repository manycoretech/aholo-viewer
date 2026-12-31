export module splat_transform.io.esz;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility.core;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.codec;
import splat_transform.io.core;
import splat_transform.io.stream_reader;

namespace splat_transform::io {
inline constexpr uint32_t ESZ_MAGIC = 0x262834;
inline constexpr float ESZ_COLOR_SCALE = splat::SH_C0 / 0.15f;
inline constexpr int32_t ESZ_ZSTD_LEVEL = 3;

Bytes read_esz_segment(StreamReader& reader) {
    const auto length = reader.read<uint32_t>();
    return codec::decode_webp(reader.take(length)).rgba;
}

void require_size(const Bytes& bytes, size_t expected) {
    if (bytes.size() < expected) {
        throw std::runtime_error("Invalid ESZ segment size");
    }
}

void require_u32_segment(uint64_t size) {
    if (size > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("ESZ segment exceeds 32-bit length");
    }
}

template<std::invocable<std::span<const std::byte>, size_t, size_t> F>
void read_esz_high_segment(StreamReader& reader, size_t count, size_t page_bytes, F&& decode) {
    const uint64_t expected_bytes = static_cast<uint64_t>(count) * 16;
    if (static_cast<uint64_t>(reader.read<uint32_t>()) != expected_bytes) {
        throw std::runtime_error("Invalid ESZ segment size");
    }
    decode_records(reader, count, 16, std::forward<F>(decode), page_bytes);
}

splat::Splat read_esz_stream(StreamReader& source, uint32_t max_sh_degree) {
    auto reader = zstd_reader(source);
    if (reader.read<uint32_t>() != ESZ_MAGIC) {
        throw std::runtime_error("Invalid ESZ magic");
    }
    const auto meta_bytes = reader.take(reader.read<uint32_t>());
    const auto meta =
        Json::parse(std::string_view(reinterpret_cast<const char*>(meta_bytes.data()), meta_bytes.size()));
    if (meta.at("version") != 2) {
        throw std::runtime_error("Unsupported ESZ version");
    }
    const auto layout = meta.at("layout").get<std::string>();
    const auto degree = meta.at("shDegree").get<uint32_t>();
    splat::Splat output(meta.at("counts").get<size_t>(), retained_sh_degree(degree, max_sh_degree, 3));
    const auto source_sh_count = splat::SH_COUNTS[degree];
    if (layout == "low") {
        {
            const auto low = read_esz_segment(reader), high = read_esz_segment(reader);
            require_size(low, output.size() * 4);
            require_size(high, output.size() * 4);
            std::array<float, 3> mins {}, scales {};
            for (size_t c = 0; c < 3; ++c) {
                mins[c] = codec::signed_log(meta.at("box").at("min").at(c).get<float>());
                const float max = codec::signed_log(meta.at("box").at("max").at(c).get<float>());
                scales[c] = (max - mins[c]) / 65535;
            }
            parallel_rows(
                output.size(),
                [&](size_t first, size_t end) {
                    for (size_t row = first; row < end;) {
                        const size_t page = row >> splat::Splat::PAGE_SHIFT;
                        const size_t local_begin = row & splat::Splat::PAGE_MASK;
                        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                        auto chunk = output.pin_write_chunk(page, splat::ColHot, false, storage::PinHint::Streaming);
                        auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z();
                        for (size_t k = 0; k < rows_in_page; ++k) {
                            const size_t i = row + k;
                            const size_t l = local_begin + k;
                            const auto vx = std::to_integer<uint32_t>(low[i * 4 + 0]) |
                                            (std::to_integer<uint32_t>(high[i * 4 + 0]) << 8);
                            const auto vy = std::to_integer<uint32_t>(low[i * 4 + 1]) |
                                            (std::to_integer<uint32_t>(high[i * 4 + 1]) << 8);
                            const auto vz = std::to_integer<uint32_t>(low[i * 4 + 2]) |
                                            (std::to_integer<uint32_t>(high[i * 4 + 2]) << 8);
                            xs[l] = codec::signed_exp(mins[0] + scales[0] * vx);
                            ys[l] = codec::signed_exp(mins[1] + scales[1] * vy);
                            zs[l] = codec::signed_exp(mins[2] + scales[2] * vz);
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColHot, 0)
            );
        }
        {
            const auto scales = read_esz_segment(reader);
            require_size(scales, output.size() * 4);
            parallel_rows(
                output.size(),
                [&](size_t first, size_t end) {
                    for (size_t row = first; row < end;) {
                        const size_t page = row >> splat::Splat::PAGE_SHIFT;
                        const size_t local_begin = row & splat::Splat::PAGE_MASK;
                        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                        auto chunk = output.pin_write_chunk(page, splat::ColShape, false, storage::PinHint::Streaming);
                        auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
                        for (size_t k = 0; k < rows_in_page; ++k) {
                            const size_t i = row + k;
                            const size_t l = local_begin + k;
                            sxs[l] = std::exp(std::to_integer<uint8_t>(scales[i * 4 + 0]) / 16.0f - 10);
                            sys[l] = std::exp(std::to_integer<uint8_t>(scales[i * 4 + 1]) / 16.0f - 10);
                            szs[l] = std::exp(std::to_integer<uint8_t>(scales[i * 4 + 2]) / 16.0f - 10);
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColShape, 0)
            );
        }
        {
            const auto quaternions = read_esz_segment(reader);
            require_size(quaternions, output.size() * 4);
            parallel_rows(
                output.size(),
                [&](size_t first, size_t end) {
                    for (size_t row = first; row < end;) {
                        const size_t page = row >> splat::Splat::PAGE_SHIFT;
                        const size_t local_begin = row & splat::Splat::PAGE_MASK;
                        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                        auto chunk = output.pin_write_chunk(page, splat::ColShape, false, storage::PinHint::Streaming);
                        auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();
                        for (size_t k = 0; k < rows_in_page; ++k) {
                            const size_t i = row + k;
                            const size_t l = local_begin + k;
                            auto q = codec::decode_quaternion(std::span(quaternions).subspan(i * 4, 4));
                            q.normalize();
                            qxs[l] = q.x();
                            qys[l] = q.y();
                            qzs[l] = q.z();
                            qws[l] = q.w();
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColShape, 0)
            );
        }
        {
            const auto colors = read_esz_segment(reader);
            require_size(colors, output.size() * 4);
            parallel_rows(
                output.size(),
                [&](size_t first, size_t end) {
                    for (size_t row = first; row < end;) {
                        const size_t page = row >> splat::Splat::PAGE_SHIFT;
                        const size_t local_begin = row & splat::Splat::PAGE_MASK;
                        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                        auto chunk = output.pin_write_chunk(
                            page, splat::ColColor | splat::ColHot, false, storage::PinHint::Streaming
                        );
                        auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
                        auto alphas = chunk.alpha();
                        for (size_t k = 0; k < rows_in_page; ++k) {
                            const size_t i = row + k;
                            const size_t l = local_begin + k;
                            rs[l] = ((std::to_integer<uint8_t>(colors[i * 4 + 0]) / 255.0f - 0.5f) * ESZ_COLOR_SCALE + 0.5f);
                            gs[l] = ((std::to_integer<uint8_t>(colors[i * 4 + 1]) / 255.0f - 0.5f) * ESZ_COLOR_SCALE + 0.5f);
                            bs[l] = ((std::to_integer<uint8_t>(colors[i * 4 + 2]) / 255.0f - 0.5f) * ESZ_COLOR_SCALE + 0.5f);
                            alphas[l] = static_cast<float>(std::to_integer<uint8_t>(colors[i * 4 + 3]) / 255.0f);
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColColor | splat::ColHot, 0)
            );
        }
        if (degree) {
            const auto sh = read_esz_segment(reader);
            const size_t coefficients = source_sh_count / 3;
            require_size(sh, output.size() * coefficients * 4);
            const size_t retained_sh = output.sh_count();
            const size_t retained_coeffs = retained_sh / 3;
            if (retained_sh) {
                parallel_rows(
                    output.size(),
                    [&](size_t first, size_t end) {
                        for (size_t row = first; row < end;) {
                            const size_t page = row >> splat::Splat::PAGE_SHIFT;
                            const size_t local_begin = row & splat::Splat::PAGE_MASK;
                            const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                            const bool full_page = local_begin == 0 && rows_in_page == output.page_row_count(page);
                            auto chunk =
                                output.pin_write_chunk(page, splat::ColSH, full_page, storage::PinHint::Streaming);
                            float* sh_rest = chunk.sh_rest().data();
                            for (size_t k = 0; k < rows_in_page; ++k) {
                                const size_t i = row + k;
                                float* sh_out = sh_rest + (local_begin + k) * retained_sh;
                                for (size_t j = 0; j < retained_coeffs; ++j) {
                                    for (size_t c = 0; c < 3; ++c) {
                                        sh_out[j * 3 + c] =
                                            (std::to_integer<int32_t>(sh[(i * coefficients + j) * 4 + c]) - 128) /
                                            128.0f;
                                    }
                                }
                            }
                            row += rows_in_page;
                        }
                    },
                    splat_chunk_bytes(splat::ColSH, retained_sh)
                );
            }
        }
    } else if (layout == "high") {
        read_esz_high_segment(
            reader, output.size(), splat_chunk_bytes(splat::ColHot, 0),
            [&](std::span<const std::byte> bytes, size_t first, size_t count) {
                ByteReader centers(bytes);
                const size_t end = first + count;
                for (size_t row = first; row < end;) {
                    const size_t page = row >> splat::Splat::PAGE_SHIFT;
                    const size_t local_begin = row & splat::Splat::PAGE_MASK;
                    const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                    const bool full_page = local_begin == 0 && rows_in_page == output.page_row_count(page);
                    auto chunk = output.pin_write_chunk(page, splat::ColHot, full_page, storage::PinHint::Streaming);
                    auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z(), alphas = chunk.alpha();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        const size_t l = local_begin + k;
                        xs[l] = centers.read<float>();
                        ys[l] = centers.read<float>();
                        zs[l] = centers.read<float>();
                        alphas[l] = from_half(centers.read<uint16_t>());
                        centers.take(2);
                    }
                    row += rows_in_page;
                }
            }
        );
        read_esz_high_segment(
            reader, output.size(), splat_chunk_bytes(splat::ColShape | splat::ColColor, 0),
            [&](std::span<const std::byte> bytes, size_t first, size_t count) {
                ByteReader attributes(bytes);
                const size_t end = first + count;
                for (size_t row = first; row < end;) {
                    const size_t page = row >> splat::Splat::PAGE_SHIFT;
                    const size_t local_begin = row & splat::Splat::PAGE_MASK;
                    const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                    const bool full_page = local_begin == 0 && rows_in_page == output.page_row_count(page);
                    auto chunk = output.pin_write_chunk(
                        page, splat::ColShape | splat::ColColor, full_page, storage::PinHint::Streaming
                    );
                    auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
                    auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
                    auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();
                    for (size_t k = 0; k < rows_in_page; ++k) {
                        const size_t l = local_begin + k;
                        rs[l] = from_half(attributes.read<uint16_t>());
                        gs[l] = from_half(attributes.read<uint16_t>());
                        bs[l] = from_half(attributes.read<uint16_t>());
                        sxs[l] = std::exp(from_half(attributes.read<uint16_t>()));
                        sys[l] = std::exp(from_half(attributes.read<uint16_t>()));
                        szs[l] = std::exp(from_half(attributes.read<uint16_t>()));
                        auto q = codec::decode_oct_quaternion(attributes.read<uint32_t>());
                        q.normalize();
                        qxs[l] = q.x();
                        qys[l] = q.y();
                        qzs[l] = q.z();
                        qws[l] = q.w();
                    }
                    row += rows_in_page;
                }
            }
        );
        const size_t retained_sh = output.sh_count();
        const size_t retained_coeffs = retained_sh / 3;
        for (size_t group = 0; group < source_sh_count / 3; group += 4) {
            if (group >= retained_coeffs) {
                const uint64_t expected_bytes = static_cast<uint64_t>(output.size()) * 16;
                if (static_cast<uint64_t>(reader.read<uint32_t>()) != expected_bytes) {
                    throw std::runtime_error("Invalid ESZ segment size");
                }
                reader.skip(static_cast<size_t>(expected_bytes));
                continue;
            }
            read_esz_high_segment(
                reader, output.size(), splat_chunk_bytes(splat::ColSH, retained_sh),
                [&](std::span<const std::byte> bytes, size_t first, size_t count) {
                    ByteReader sh(bytes);
                    const size_t end = first + count;
                    for (size_t row = first; row < end;) {
                        const size_t page = row >> splat::Splat::PAGE_SHIFT;
                        const size_t local_begin = row & splat::Splat::PAGE_MASK;
                        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                        auto chunk = output.pin_write_chunk(page, splat::ColSH, false, storage::PinHint::Streaming);
                        float* sh_rest = chunk.sh_rest().data();
                        for (size_t k = 0; k < rows_in_page; ++k) {
                            float* sh_out = sh_rest + (local_begin + k) * retained_sh;
                            for (size_t j = 0; j < 4; ++j) {
                                const auto value = sh.read<uint32_t>();
                                if (group + j < retained_coeffs) {
                                    const size_t base = (group + j) * 3;
                                    sh_out[base + 0] = static_cast<float>(((value >> 21) & 2047) / 2047.0f * 2 - 1);
                                    sh_out[base + 1] = static_cast<float>(((value >> 11) & 1023) / 1023.0f * 2 - 1);
                                    sh_out[base + 2] = static_cast<float>((value & 2047) / 2047.0f * 2 - 1);
                                }
                            }
                        }
                        row += rows_in_page;
                    }
                }
            );
        }
    } else {
        throw std::runtime_error("Unsupported ESZ layout");
    }
    reader.require_end();
    return output;
}

void validate_esz_capacity(size_t count, uint32_t degree, bool high_precision) {
    if (high_precision) {
        require_u32_segment(static_cast<uint64_t>(count) * 16);
        return;
    }
    const size_t texels = degree ? count * (splat::SH_COUNTS[degree] / 3) : count;
    const auto [w, h] = codec::texture_size(texels);
    if (w > codec::MAX_WEBP_DIMENSION || h > codec::MAX_WEBP_DIMENSION) {
        throw std::runtime_error("ESZ texture dimensions exceed WebP 16383x16383 limit");
    }
}

void encode_esz_high_row(
    const splat::SplatChunkReadView& chunk, size_t local, size_t seg_idx, size_t coefficients, size_t group,
    std::byte* out
) noexcept {
    constexpr std::array<uint32_t, 3> RGB_BITS { 11, 10, 11 };
    constexpr std::array<uint32_t, 3> MASKS {
        (1u << RGB_BITS[0]) - 1,
        (1u << RGB_BITS[1]) - 1,
        (1u << RGB_BITS[2]) - 1,
    };
    if (seg_idx == 0) {
        encode_scalar(out + 0, chunk.x()[local]);
        encode_scalar(out + 4, chunk.y()[local]);
        encode_scalar(out + 8, chunk.z()[local]);
        encode_scalar(out + 12, to_half(chunk.alpha()[local]));
        encode_scalar(out + 14, static_cast<uint16_t>(0));
    } else if (seg_idx == 1) {
        encode_scalar(out + 0, to_half(chunk.red()[local]));
        encode_scalar(out + 2, to_half(chunk.green()[local]));
        encode_scalar(out + 4, to_half(chunk.blue()[local]));
        encode_scalar(out + 6, to_half(std::log(chunk.scale_x()[local])));
        encode_scalar(out + 8, to_half(std::log(chunk.scale_y()[local])));
        encode_scalar(out + 10, to_half(std::log(chunk.scale_z()[local])));
        const Eigen::Quaternionf q(
            chunk.quat_w()[local], chunk.quat_x()[local], chunk.quat_y()[local], chunk.quat_z()[local]
        );
        encode_scalar(out + 12, codec::encode_oct_quaternion(q));
    } else {
        const auto sh = chunk.sh_row(local);
        for (size_t j = 0; j < 4; ++j) {
            uint32_t value = 0;
            if (group + j < coefficients) {
                const size_t base = (group + j) * 3;
                auto quantize = [&](size_t c) {
                    const auto m = MASKS[c];
                    return static_cast<uint32_t>(std::clamp(
                        (sh[base + c] * 0.5f + 0.5f) * m, 0.0f, static_cast<float>(m)
                    ));
                };
                value = (quantize(0) << (RGB_BITS[1] + RGB_BITS[2])) | (quantize(1) << RGB_BITS[2]) | quantize(2);
            }
            encode_scalar(out + j * 4, value);
        }
    }
}

void encode_esz_high_rows(
    const splat::Splat& data, std::span<const splat::SplatChunkReadView> pinned_chunks,
    const RowOrder& order, size_t seg_idx, size_t coefficients, size_t first, size_t count, std::byte* out,
    bool parallel
) {
    const size_t group = seg_idx >= 2 ? (seg_idx - 2) * 4 : 0;
    const uint32_t mask = seg_idx == 0   ? splat::ColHot
                          : seg_idx == 1 ? (splat::ColShape | splat::ColColor)
                                         : splat::ColSH;
    for_each_indexed_range(
        data, pinned_chunks, order, first, count, mask, parallel,
        [&](size_t out_row, const splat::SplatChunkReadView& chunk, size_t local) {
            encode_esz_high_row(chunk, local, seg_idx, coefficients, group, out + (out_row - first) * 16);
        }
    );
}

uint64_t esz_low_prepin_extra_bytes(size_t row_count, uint32_t degree) noexcept {
    if (row_count == 0) {
        return 64ULL << 20;
    }
    const auto [w, h] = codec::texture_size(row_count);
    uint64_t peak_working_bytes = static_cast<uint64_t>(w) * h * 4 * 5;
    if (degree) {
        const auto coefficients = splat::SH_COUNTS[degree] / 3;
        const auto [sh_w, sh_h] = codec::texture_size(row_count * coefficients);
        peak_working_bytes = std::max(peak_working_bytes, static_cast<uint64_t>(sh_w) * sh_h * 4 * 4);
    }
    return std::max<uint64_t>(64ULL << 20, peak_working_bytes + (16ULL << 20));
}

void write_esz_stream(
    const splat::Splat& data, const RowOrder& order, bool high_precision, const ShBits& sh_bits,
    uint32_t degree, const codec::WriteChunk& write_chunk
) {
    auto& logger = utility::logger();
    logger.info(high_precision ? "ESZ encoding high mode" : "ESZ encoding low mode");
    const auto coefficients = splat::SH_COUNTS[degree] / 3;
    uint32_t low_width = 0;
    uint32_t low_height = 0;
    size_t low_rgba_size = 0;
    uint64_t prepin_extra = 64ULL << 20;
    if (!high_precision) {
        const auto [w, h] = codec::texture_size(order.size());
        low_width = w;
        low_height = h;
        low_rgba_size = static_cast<size_t>(low_width) * low_height * 4;
        prepin_extra = esz_low_prepin_extra_bytes(order.size(), degree);
    }

    const uint32_t pin_mask = splat::ColBase | (degree > 0 ? splat::ColSH : 0);
    auto pinned_chunks = order.empty() ? PinnedChunks {} : prepin_if_l1(data, pin_mask, prepin_extra);

    const auto bounds = row_bounds(data, pinned_chunks, order);
    const Json meta {
        { "version", 2 },
        { "layout", high_precision ? "high" : "low" },
        { "counts", order.size() },
        { "shDegree", degree },
        { "box", bounds_json(bounds) },
    };
    const auto text = meta.dump();
    Bytes header;
    header.reserve(8 + text.size());
    append(header, ESZ_MAGIC);
    append(header, static_cast<uint32_t>(text.size()));
    header.append_range(std::as_bytes(std::span(text)));

    if (high_precision) {
        const uint64_t seg_bytes_u64 = static_cast<uint64_t>(order.size()) * 16;
        require_u32_segment(seg_bytes_u64);
        const size_t seg_bytes = static_cast<size_t>(seg_bytes_u64);
        const size_t seg_stride = 4 + seg_bytes;
        const size_t num_segments = 2 + (coefficients + 3) / 4;
        const size_t total_size = header.size() + num_segments * seg_stride;
        std::array<std::byte, 4> seg_len_bytes {};
        encode_scalar(seg_len_bytes.data(), static_cast<uint32_t>(seg_bytes));

        const auto read_range = [&](size_t offset, std::span<std::byte> target) {
            while (!target.empty()) {
                if (offset < header.size()) {
                    const size_t count = std::min(target.size(), header.size() - offset);
                    std::copy_n(header.data() + offset, count, target.data());
                    offset += count;
                    target = target.subspan(count);
                    continue;
                }
                const size_t rel = offset - header.size();
                const size_t seg_idx = rel / seg_stride;
                const size_t seg_off = rel % seg_stride;
                if (seg_off < 4) {
                    const size_t count = std::min(target.size(), 4 - seg_off);
                    std::copy_n(seg_len_bytes.data() + seg_off, count, target.data());
                    offset += count;
                    target = target.subspan(count);
                    continue;
                }
                const size_t payload_off = seg_off - 4;
                const size_t count = std::min(target.size(), seg_bytes - payload_off);
                auto slice = target.first(count);
                size_t first_row = payload_off / 16;
                const size_t skip = payload_off % 16;
                std::array<std::byte, 16> partial {};
                if (skip) {
                    encode_esz_high_rows(
                        data, pinned_chunks, order, seg_idx, coefficients, first_row++, 1, partial.data(), false
                    );
                    const size_t n = std::min(slice.size(), 16 - skip);
                    std::copy_n(partial.data() + skip, n, slice.data());
                    slice = slice.subspan(n);
                }
                const size_t full_rows = slice.size() / 16;
                if (full_rows) {
                    encode_esz_high_rows(
                        data, pinned_chunks, order, seg_idx, coefficients, first_row, full_rows, slice.data(), true
                    );
                    first_row += full_rows;
                    slice = slice.subspan(full_rows * 16);
                }
                if (!slice.empty()) {
                    encode_esz_high_rows(
                        data, pinned_chunks, order, seg_idx, coefficients, first_row, 1, partial.data(), false
                    );
                    std::copy_n(partial.data(), slice.size(), slice.data());
                }
                offset += count;
                target = target.subspan(count);
            }
        };
        codec::zstd_stream(total_size, read_range, write_chunk, ESZ_ZSTD_LEVEL);
        return;
    }

    const auto cache = storage::TieredCache::current();
    const bool constrained = cache && !cache->budget().is_unlimited();
    auto reserve_rgba = [&](uint64_t bytes) -> storage::ScopedReservation {
        return constrained ? cache->budget().reserve_compute(bytes) : storage::ScopedReservation {};
    };

    const uint32_t width = low_width;
    const uint32_t height = low_height;
    const size_t rgba_size = low_rgba_size;
    std::vector<Bytes> encoded_segments;
    encoded_segments.reserve(6);
    auto push_image = [&](const Bytes& bytes, uint32_t w, uint32_t h) {
        auto webp_reservation = reserve_rgba(static_cast<uint64_t>(bytes.size()) * 3);
        auto webp = codec::encode_webp(bytes, w, h);
        webp_reservation.release();
        require_u32_segment(webp.size());
        encoded_segments.push_back(std::move(webp));
    };

    {
        auto means_time = logger.time("ESZ encoding means");
        auto means_reservation = reserve_rgba(static_cast<uint64_t>(rgba_size) * 2);
        Bytes low(rgba_size, std::byte { 255 }), high(rgba_size, std::byte { 255 });
        std::array<float, 3> mins {}, scales {};
        for (size_t c = 0; c < 3; ++c) {
            mins[c] = codec::signed_log(bounds.min()[c]);
            const float max = codec::signed_log(bounds.max()[c]);
            scales[c] = 65535 / std::max(max - mins[c], 1e-9f);
        }
        for_each_indexed_row(
            data, pinned_chunks, order, splat::ColHot, true,
            [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
                const std::array<float, 3> xyz { chunk.x()[local], chunk.y()[local], chunk.z()[local] };
                for (size_t c = 0; c < 3; ++c) {
                    const auto value = static_cast<uint32_t>(std::clamp(
                        std::floor((codec::signed_log(xyz[c]) - mins[c]) * scales[c] + 0.5f), 0.0f, 65535.0f
                    ));
                    low[i * 4 + c] = static_cast<std::byte>(value & 255);
                    high[i * 4 + c] = static_cast<std::byte>((value >> 8) & 255);
                }
            }
        );
        push_image(low, width, height);
        push_image(high, width, height);
        means_time.finish();
    }

    {
        auto pixels_reservation = reserve_rgba(rgba_size);
        Bytes pixels(rgba_size, std::byte { 255 });
        {
            auto scales_time = logger.time("ESZ encoding scales");
            for_each_indexed_row(
                data, pinned_chunks, order, splat::ColShape, true,
                [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
                    pixels[i * 4 + 0] = codec::quantize_byte((std::log(chunk.scale_x()[local]) + 10) * 16);
                    pixels[i * 4 + 1] = codec::quantize_byte((std::log(chunk.scale_y()[local]) + 10) * 16);
                    pixels[i * 4 + 2] = codec::quantize_byte((std::log(chunk.scale_z()[local]) + 10) * 16);
                }
            );
            push_image(pixels, width, height);
            scales_time.finish();
        }
        {
            auto quats_time = logger.time("ESZ encoding quats");
            std::ranges::fill(pixels, std::byte {});
            for_each_indexed_row(
                data, pinned_chunks, order, splat::ColShape, true,
                [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
                    const Eigen::Quaternionf q(
                        chunk.quat_w()[local], chunk.quat_x()[local], chunk.quat_y()[local], chunk.quat_z()[local]
                    );
                    const auto quat = codec::encode_quaternion(q, true);
                    std::ranges::copy(quat, pixels.begin() + i * 4);
                }
            );
            push_image(pixels, width, height);
            quats_time.finish();
        }
        {
            auto colors_time = logger.time("ESZ encoding sh0");
            std::ranges::fill(pixels, std::byte { 255 });
            for_each_indexed_row(
                data, pinned_chunks, order, splat::ColColor | splat::ColHot, true,
                [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
                    pixels[i * 4 + 0] =
                        codec::quantize_byte(((chunk.red()[local] - 0.5f) / ESZ_COLOR_SCALE + 0.5f) * 255);
                    pixels[i * 4 + 1] =
                        codec::quantize_byte(((chunk.green()[local] - 0.5f) / ESZ_COLOR_SCALE + 0.5f) * 255);
                    pixels[i * 4 + 2] =
                        codec::quantize_byte(((chunk.blue()[local] - 0.5f) / ESZ_COLOR_SCALE + 0.5f) * 255);
                    pixels[i * 4 + 3] = codec::quantize_byte(chunk.alpha()[local] * 255);
                }
            );
            push_image(pixels, width, height);
            colors_time.finish();
        }
    }
    if (degree) {
        auto sh_time = logger.time("ESZ encoding shN");
        const auto steps = codec::sh_quantization_steps(sh_bits);
        const auto [w, h] = codec::texture_size(order.size() * coefficients);
        const size_t sh_rgba_size = static_cast<size_t>(w) * h * 4;
        auto sh_reservation = reserve_rgba(sh_rgba_size);
        Bytes pixels(sh_rgba_size, std::byte { 255 });
        for_each_indexed_row(
            data, pinned_chunks, order, splat::ColSH, true,
            [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
                const auto sh = chunk.sh_row(local);
                for (size_t j = 0; j < coefficients; ++j) {
                    for (size_t c = 0; c < 3; ++c) {
                        pixels[(i * coefficients + j) * 4 + c] = codec::quantize_sh(sh[j * 3 + c], steps[j]);
                    }
                }
            }
        );
        push_image(pixels, w, h);
    }
    pinned_chunks.clear();

    // Build flat piece table of (header, len0, seg0, len1, seg1, ...) and stream through Zstd.
    std::vector<size_t> piece_offsets;
    piece_offsets.reserve(encoded_segments.size() + 2);
    piece_offsets.push_back(0);
    piece_offsets.push_back(header.size());
    for (const auto& seg : encoded_segments) {
        piece_offsets.push_back(piece_offsets.back() + 4 + seg.size());
    }
    const size_t total_size = piece_offsets.back();
    const auto read_range = [&](size_t offset, std::span<std::byte> target) {
        while (!target.empty()) {
            const size_t piece =
                static_cast<size_t>(std::ranges::upper_bound(piece_offsets, offset) - piece_offsets.begin()) - 1;
            const size_t local_off = offset - piece_offsets[piece];
            if (piece == 0) {
                const size_t count = std::min(target.size(), header.size() - local_off);
                std::copy_n(header.data() + local_off, count, target.data());
                offset += count;
                target = target.subspan(count);
            } else {
                const auto& seg = encoded_segments[piece - 1];
                if (local_off < 4) {
                    std::array<std::byte, 4> len_bytes {};
                    encode_scalar(len_bytes.data(), static_cast<uint32_t>(seg.size()));
                    const size_t count = std::min(target.size(), 4 - local_off);
                    std::copy_n(len_bytes.data() + local_off, count, target.data());
                    offset += count;
                    target = target.subspan(count);
                } else {
                    const size_t payload_off = local_off - 4;
                    const size_t count = std::min(target.size(), seg.size() - payload_off);
                    std::copy_n(seg.data() + payload_off, count, target.data());
                    offset += count;
                    target = target.subspan(count);
                }
            }
        }
    };
    codec::zstd_stream(total_size, read_range, write_chunk, ESZ_ZSTD_LEVEL);
}

export class EszFile final : public IFile {
public:
    explicit EszFile(bool high_precision = false, ShBits sh_bits = FileOptions::default_sh_bits)
        : high_precision_(high_precision), sh_bits_(clamp_sh_bits(sh_bits)) {}

    std::string_view name() const noexcept override { return "ESZ"; }
    uint32_t max_sh_degree() const noexcept override { return 3; }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
        StreamReader reader(path);
        return read_esz_stream(reader, max_sh_degree);
    }

    void write(
        const std::filesystem::path& path, const splat::Splat& data, std::span<const uint32_t> indices
    ) const override {
        const RowOrder order(data, indices);
        const auto degree = std::min(data.sh_degree, this->max_sh_degree());
        validate_esz_capacity(order.size(), degree, this->high_precision_);
        FileStream stream(path, FileStream::Access::Write);
        write_esz_stream(
            data, order, this->high_precision_, this->sh_bits_, degree,
            [&](std::span<const std::byte> chunk) { stream.write(chunk); }
        );
        stream.close();
    }

    uint64_t prepin_extra_bytes(size_t row_count, uint32_t sh_degree) const noexcept override {
        if (this->high_precision_) {
            return 64ULL << 20;
        }
        return esz_low_prepin_extra_bytes(row_count, std::min(sh_degree, this->max_sh_degree()));
    }

private:
    bool high_precision_;
    ShBits sh_bits_;
};
} // namespace splat_transform::io
