export module splat_transform.io.sog;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.spatial;
import splat_transform.codec;
import splat_transform.io.core;
import splat_transform.io.zip_archive;
import splat_transform.io.stream_reader;
import splat_transform.io.resource;

namespace splat_transform::io {
constexpr uint32_t sog_max_sh_degree(int32_t version) noexcept { return version == 3 ? 4 : 3; }

splat::Splat read_sog_resources(const Resources& resources, uint32_t max_sh_degree) {
    const auto& meta = resources.meta;
    const int32_t version = meta.value("version", 1);
    if (version != 1 && version != 2 && version != 3) {
        throw std::runtime_error("Unsupported SOG version");
    }
    size_t count = 0;
    uint32_t degree = 0;
    const bool has_sh = meta.contains("shN") && !meta.at("shN").is_null();
    if (version == 1) {
        if (meta.at("quats").value("encoding", "") != "quaternion_packed") {
            throw std::runtime_error("Unsupported SOG quaternion encoding");
        }
        count = meta.at("means").at("shape").at(0).get<size_t>();
        if (has_sh) {
            const auto sh = meta.at("shN").at("shape").at(1).get<size_t>();
            const auto found = std::ranges::find(splat::SH_COUNTS, sh);
            if (found == splat::SH_COUNTS.end()) {
                throw std::runtime_error("Unsupported SOG ShCoefficients shape");
            }
            degree = static_cast<uint32_t>(found - splat::SH_COUNTS.begin());
        }
    } else {
        count = meta.at("count").get<size_t>();
        if (has_sh) {
            degree = meta.at("shN").at("bands").get<uint32_t>();
        }
    }
    splat::Splat output(count, retained_sh_degree(degree, max_sh_degree, sog_max_sh_degree(version)));

    auto get_group_files = [&](const char* group, size_t expected) -> std::vector<std::string> {
        const auto& files = meta.at(group).at("files");
        if (!files.is_array() || files.size() != expected) {
            throw std::runtime_error("Invalid SOG texture count for " + std::string(group));
        }
        return files | std::views::transform([](const Json& entry) { return entry.get<std::string>(); }) |
               std::ranges::to<std::vector>();
    };
    const auto means_files = get_group_files("means", 2);
    const auto scales_files = get_group_files("scales", 1);
    const auto quats_files = get_group_files("quats", 1);
    const auto sh0_files = get_group_files("sh0", 1);
    const auto shn_files = has_sh ? get_group_files("shN", 2) : std::vector<std::string> {};

    uint32_t ref_width = 0, ref_height = 0;
    auto validate_image = [&](const codec::Image& image, bool set_reference = false) {
        if (set_reference) {
            ref_width = image.width;
            ref_height = image.height;
        }
        if (image.rgba.size() / 4 < count || image.width != ref_width || image.height != ref_height) {
            throw std::runtime_error("Invalid SOG texture dimensions");
        }
    };

    // Decode one attribute group at a time and release each RGBA texture immediately
    // after streaming it into its target Splat partition.
    {
        const auto means_l = codec::decode_webp(resources.read(means_files[0]));
        const auto means_u = codec::decode_webp(resources.read(means_files[1]));
        validate_image(means_l, true);
        validate_image(means_u);
        if (count) {
            const auto& means = meta.at("means");
            const auto mean_min = means.at("mins").get<std::array<float, 3>>();
            const auto mean_max = means.at("maxs").get<std::array<float, 3>>();
            parallel_rows(
                count,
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
                            const uint32_t vx = std::to_integer<uint32_t>(means_l.rgba[i * 4 + 0]) |
                                                (std::to_integer<uint32_t>(means_u.rgba[i * 4 + 0]) << 8);
                            const uint32_t vy = std::to_integer<uint32_t>(means_l.rgba[i * 4 + 1]) |
                                                (std::to_integer<uint32_t>(means_u.rgba[i * 4 + 1]) << 8);
                            const uint32_t vz = std::to_integer<uint32_t>(means_l.rgba[i * 4 + 2]) |
                                                (std::to_integer<uint32_t>(means_u.rgba[i * 4 + 2]) << 8);
                            xs[l] = codec::signed_exp(mean_min[0] + (mean_max[0] - mean_min[0]) / 65535 * vx);
                            ys[l] = codec::signed_exp(mean_min[1] + (mean_max[1] - mean_min[1]) / 65535 * vy);
                            zs[l] = codec::signed_exp(mean_min[2] + (mean_max[2] - mean_min[2]) / 65535 * vz);
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColHot, 0)
            );
        }
    }

    {
        const auto scales_img = codec::decode_webp(resources.read(scales_files[0]));
        validate_image(scales_img);
        if (count) {
            const auto& scales = meta.at("scales");
            std::array<float, 3> scale_min {}, scale_max {};
            std::array<float, 256> scale_codebook {};
            if (version == 1) {
                scale_min = scales.at("mins").get<std::array<float, 3>>();
                scale_max = scales.at("maxs").get<std::array<float, 3>>();
            } else {
                scale_codebook = scales.at("codebook").get<std::array<float, 256>>();
            }
            parallel_rows(
                count,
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
                            const auto decode = [&](size_t c) {
                                const auto s = std::to_integer<uint8_t>(scales_img.rgba[i * 4 + c]);
                                const float val = version == 1 ? (scale_min[c] + (scale_max[c] - scale_min[c]) / 255 * s)
                                                               : scale_codebook[s];
                                return std::exp(val);
                            };
                            sxs[l] = decode(0);
                            sys[l] = decode(1);
                            szs[l] = decode(2);
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColShape, 0)
            );
        }
    }

    {
        const auto quats_img = codec::decode_webp(resources.read(quats_files[0]));
        validate_image(quats_img);
        if (count) {
            parallel_rows(
                count,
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
                            auto q = version == 3
                                         ? codec::decode_exp_quaternion(std::span(quats_img.rgba).subspan(i * 4, 3))
                                         : codec::decode_quaternion(std::span(quats_img.rgba).subspan(i * 4, 4));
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
    }

    {
        const auto sh0_img = codec::decode_webp(resources.read(sh0_files[0]));
        validate_image(sh0_img);
        if (count) {
            const auto& colors = meta.at("sh0");
            std::array<float, 4> color_min {}, color_max {};
            std::array<float, 256> color_codebook {};
            if (version == 1) {
                color_min = colors.at("mins").get<std::array<float, 4>>();
                color_max = colors.at("maxs").get<std::array<float, 4>>();
            } else {
                color_codebook = colors.at("codebook").get<std::array<float, 256>>();
            }
            parallel_rows(
                count,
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
                            const auto decode_c = [&](size_t c) {
                                const auto color = std::to_integer<uint8_t>(sh0_img.rgba[i * 4 + c]);
                                const float val =
                                    version == 1 ? (color_min[c] + (color_max[c] - color_min[c]) / 255 * color)
                                                 : color_codebook[color];
                                return splat::SH_C0 * val + 0.5f;
                            };
                            rs[l] = decode_c(0);
                            gs[l] = decode_c(1);
                            bs[l] = decode_c(2);
                            const auto alpha = sh0_img.rgba[i * 4 + 3];
                            float opacity = version == 3 ? codec::decode_sog_opacity(alpha)
                                                         : std::to_integer<uint8_t>(alpha) / 255.0f;
                            if (version == 1) {
                                opacity = 1 / (1 + std::exp(-(color_min[3] + (color_max[3] - color_min[3]) * opacity)));
                            }
                            alphas[l] = opacity;
                        }
                        row += rows_in_page;
                    }
                },
                splat_chunk_bytes(splat::ColColor | splat::ColHot, 0)
            );
        }
    }

    if (has_sh) {
        const auto centroids_img = codec::decode_webp(resources.read(shn_files[0]));
        const auto labels_img = codec::decode_webp(resources.read(shn_files[1]));
        validate_image(labels_img);
        const auto& sh = meta.at("shN");
        const size_t coefficients = splat::SH_COUNTS[degree] / 3;
        const size_t retained_sh = output.sh_count();
        const size_t retained = retained_sh / 3;
        const size_t palette_count =
            version == 1 ? centroids_img.rgba.size() / (15 * 4) : sh.at("count").get<size_t>();
        float sh_min = 0, sh_scale = 0;
        std::array<float, 256> sh_codebook {};
        if (count && retained) {
            if (version == 1) {
                sh_min = sh.at("mins").get<float>();
                sh_scale = (sh.at("maxs").get<float>() - sh_min) / 255;
            } else {
                sh_codebook = sh.at("codebook").get<std::array<float, 256>>();
            }
        }
        auto label_offset = [&](size_t i) -> size_t {
            const size_t label = std::to_integer<uint32_t>(labels_img.rgba[i * 4]) |
                                 (std::to_integer<uint32_t>(labels_img.rgba[i * 4 + 1]) << 8) |
                                 (version == 3 ? std::to_integer<uint32_t>(labels_img.rgba[i * 4 + 2]) << 16 : 0);
            const size_t offset = version == 1 ? ((label >> 6) * centroids_img.width + (label & 63) * 15) * 4
                                               : label * coefficients * 4;
            if (label >= palette_count || offset > centroids_img.rgba.size() ||
                coefficients * 4 > centroids_img.rgba.size() - offset) {
                throw std::runtime_error("Invalid SOG label");
            }
            return offset;
        };
        if (retained == 0) {
            for (size_t i = 0; i < count; ++i) {
                static_cast<void>(label_offset(i));
            }
        } else {
            parallel_rows(
                count,
                [&](size_t first, size_t end) {
                    for (size_t row = first; row < end;) {
                        const size_t page = row >> splat::Splat::PAGE_SHIFT;
                        const size_t local_begin = row & splat::Splat::PAGE_MASK;
                        const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                        const bool full_page = local_begin == 0 && rows_in_page == output.page_row_count(page);
                        auto chunk = output.pin_write_chunk(page, splat::ColSH, full_page, storage::PinHint::Streaming);
                        float* sh_rest = chunk.sh_rest().data();
                        for (size_t k = 0; k < rows_in_page; ++k) {
                            const size_t offset = label_offset(row + k);
                            float* sh_out = sh_rest + (local_begin + k) * retained_sh;
                            for (size_t j = 0; j < retained; ++j) {
                                for (size_t c = 0; c < 3; ++c) {
                                    const auto encoded =
                                        std::to_integer<uint8_t>(centroids_img.rgba[offset + j * 4 + c]);
                                    sh_out[j * 3 + c] =
                                        version == 1 ? (sh_min + sh_scale * encoded) : sh_codebook[encoded];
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
    return output;
}

struct EncodedTextures {
    std::vector<std::pair<std::string, Bytes>> files;
    Json metadata = Json::object();
};

EncodedTextures encode_sog_means(
    const splat::Splat& data, std::span<const splat::SplatChunkReadView> pinned_chunks, const RowOrder& order,
    uint32_t width, uint32_t height, size_t image_size, bool gather_parallel
) {
    auto elapsed = utility::logger().time("SOG encoding means");
    EncodedTextures result;
    const auto bounds = row_bounds(data, pinned_chunks, order);
    Bytes low(image_size, std::byte { 255 }), high(image_size, std::byte { 255 });
    std::array<float, 3> mins {}, scales {};
    for (size_t c = 0; c < 3; ++c) {
        const float min = codec::signed_log(bounds.min()[c]);
        const float max = codec::signed_log(bounds.max()[c]);
        mins[c] = min;
        scales[c] = 65535 / std::max(max - min, 1e-9f);
        result.metadata["means"]["mins"].push_back(min);
        result.metadata["means"]["maxs"].push_back(max);
    }
    for_each_indexed_row(
        data, pinned_chunks, order, splat::ColHot, gather_parallel,
        [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
            const std::array<float, 3> xyz { chunk.x()[local], chunk.y()[local], chunk.z()[local] };
            for (size_t c = 0; c < 3; ++c) {
                const auto value = static_cast<uint32_t>(std::clamp(
                    (codec::signed_log(xyz[c]) - mins[c]) * scales[c], 0.0f, 65535.0f
                ));
                low[i * 4 + c] = static_cast<std::byte>(value & 255);
                high[i * 4 + c] = static_cast<std::byte>((value >> 8) & 255);
            }
        }
    );
    result.files.emplace_back("means_l.webp", codec::encode_webp(low, width, height));
    Bytes().swap(low);
    result.files.emplace_back("means_u.webp", codec::encode_webp(high, width, height));
    Bytes().swap(high);
    result.metadata["means"]["files"] = { "means_l.webp", "means_u.webp" };
    return result;
}

EncodedTextures encode_sog_quats(
    const splat::Splat& data, std::span<const splat::SplatChunkReadView> pinned_chunks, const RowOrder& order,
    int32_t version, uint32_t width, uint32_t height, size_t image_size, bool gather_parallel
) {
    auto elapsed = utility::logger().time("SOG encoding quaternions");
    Bytes pixels(image_size);
    for_each_indexed_row(
        data, pinned_chunks, order, splat::ColShape, gather_parallel,
        [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
            const Eigen::Quaternionf rot(
                chunk.quat_w()[local], chunk.quat_x()[local], chunk.quat_y()[local], chunk.quat_z()[local]
            );
            if (version == 3) {
                const auto q = codec::encode_exp_quaternion(rot);
                std::ranges::copy(q, pixels.begin() + i * 4);
                pixels[i * 4 + 3] = std::byte { 255 };
            } else {
                const auto q = codec::encode_quaternion(rot, false);
                std::ranges::copy(q, pixels.begin() + i * 4);
            }
        }
    );
    EncodedTextures result;
    result.files.emplace_back("quats.webp", codec::encode_webp(pixels, width, height));
    return result;
}

EncodedTextures encode_sog_group(
    const splat::Splat& data, std::span<const splat::SplatChunkReadView> pinned_chunks, const RowOrder& order,
    int32_t version, uint32_t width, uint32_t height, size_t image_size, int32_t group, bool gather_parallel
) {
    auto elapsed = utility::logger().time(group == 0 ? "SOG encoding scales" : "SOG encoding colors");
    std::vector<splat::AttributeView> fields;
    for (size_t c = 0; c < 3; ++c) {
        fields.emplace_back(data, (group == 0 ? splat::ScaleX : splat::Red) + c);
    }
    const auto quantized =
        group == 0 ? spatial::quantize_1d(fields, [](float value) { return std::log(value); })
                   : spatial::quantize_1d(fields, [](float value) { return (value - 0.5f) / splat::SH_C0; });
    Bytes pixels(image_size);
    if (group == 0) {
        const auto fill = [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                const size_t idx = order[i];
                for (size_t c = 0; c < 3; ++c) {
                    pixels[i * 4 + c] = static_cast<std::byte>(quantized.labels(idx, c));
                }
                pixels[i * 4 + 3] = std::byte { 255 };
            }
        };
        if (gather_parallel) {
            parallel_subrange(order.size(), 4096, utility::threading::default_pool().thread_count(), fill);
        } else {
            fill(0, order.size());
        }
    } else {
        for_each_indexed_row(
            data, pinned_chunks, order, splat::ColHot, gather_parallel,
            [&](size_t i, const splat::SplatChunkReadView& chunk, size_t local) {
                const size_t idx = order[i];
                for (size_t c = 0; c < 3; ++c) {
                    pixels[i * 4 + c] = static_cast<std::byte>(quantized.labels(idx, c));
                }
                const float opacity = chunk.alpha()[local];
                pixels[i * 4 + 3] = version == 3
                                        ? codec::encode_sog_opacity(opacity)
                                        : static_cast<std::byte>(std::clamp(opacity * 255, 0.0f, 255.0f));
            }
        );
    }
    const std::string name = group == 0 ? "scales" : "sh0";
    EncodedTextures result;
    result.files.emplace_back(name + ".webp", codec::encode_webp(pixels, width, height));
    result.metadata[name] = { { "codebook", quantized.centroids }, { "files", { name + ".webp" } } };
    return result;
}

void write_sog_to_zip(
    const splat::Splat& data, const RowOrder& order, int32_t version, size_t palette_size,
    double color_error, uint32_t max_sh_degree, size_t palette_cap, uint32_t width, uint32_t height,
    ZipStreamWriter& writer
) {
    const size_t image_size = static_cast<size_t>(width) * height * 4;
    const uint64_t per_task_bytes =
        std::max<uint64_t>(static_cast<uint64_t>(image_size) * 3, static_cast<uint64_t>(order.size()) * 28);
    const auto cache = storage::TieredCache::current();
    const bool constrained = cache && !cache->budget().is_unlimited();
    auto& pool = utility::threading::default_pool();
    uint32_t texture_workers = std::max<uint32_t>(1u, std::min<uint32_t>(4u, static_cast<uint32_t>(pool.thread_count())));
    if (constrained) {
        texture_workers = std::max<uint32_t>(
            1u, cache->budget().recommended_concurrency(per_task_bytes, texture_workers)
        );
    }

    auto pinned_chunks = order.empty()
                             ? PinnedChunks {}
                             : prepin_if_l1(
                                   data, splat::ColBase,
                                   std::max<uint64_t>(64ULL << 20, per_task_bytes * texture_workers)
                               );

    std::byte maximum_opacity {};
    if (version == 3) {
        for_each_indexed_row(
            data, pinned_chunks, order, splat::ColHot, false,
            [&](size_t, const splat::SplatChunkReadView& chunk, size_t local) {
                maximum_opacity = std::max(maximum_opacity, codec::encode_sog_opacity(chunk.alpha()[local]));
            }
        );
    }

    // Preserve ordered_json's legacy key order while merging worker results.
    Json meta {
        { "version", version },
        { "count", order.size() },
        { "means", Json::object() },
        { "scales", Json::object() },
    };
    meta["quats"] = { { "files", { "quats.webp" } } };
    meta["sh0"] = Json::object();
    if (version == 3 && codec::decode_sog_opacity(maximum_opacity) > 1) {
        meta["opacity"] = { { "max", codec::decode_sog_opacity(maximum_opacity) } };
    }

    auto flush_part = [&](EncodedTextures&& part) {
        for (auto& [name, bytes] : part.files) {
            writer.add_entry(name, bytes);
            Bytes().swap(bytes);
        }
        if (!part.metadata.empty()) {
            meta.update(part.metadata);
        }
    };

    const bool gather_parallel = !pinned_chunks.empty() || texture_workers <= 1;
    std::array<std::move_only_function<EncodedTextures()>, 4> tasks {
        [&] { return encode_sog_means(data, pinned_chunks, order, width, height, image_size, gather_parallel); },
        [&] {
            return encode_sog_quats(data, pinned_chunks, order, version, width, height, image_size, gather_parallel);
        },
        [&] {
            return encode_sog_group(data, pinned_chunks, order, version, width, height, image_size, 0, gather_parallel);
        },
        [&] {
            return encode_sog_group(data, pinned_chunks, order, version, width, height, image_size, 1, gather_parallel);
        },
    };

    const auto degree = std::min(data.sh_degree, max_sh_degree);
    const bool overlap_with_sh =
        !pinned_chunks.empty() && texture_workers >= tasks.size() && degree > 0 && !order.empty();
    storage::ScopedReservation overlap_reservation;
    std::optional<utility::threading::TaskGroup<EncodedTextures>> overlap_tasks;

    if (overlap_with_sh) {
        if (constrained) {
            overlap_reservation = cache->budget().reserve_compute(per_task_bytes * tasks.size());
        }
        overlap_tasks.emplace(pool, tasks.size());
        for (auto& task : tasks) {
            overlap_tasks->submit(std::move(task));
        }
    } else {
        // Run bounded waves of at most texture_workers concurrent encoders, flushing
        // each completed WebP entry into ZipStreamWriter before starting SH clustering.
        for (size_t base = 0; base < tasks.size(); base += texture_workers) {
            const size_t wave = std::min<size_t>(texture_workers, tasks.size() - base);
            storage::ScopedReservation wave_reservation;
            if (constrained) {
                wave_reservation = cache->budget().reserve_compute(per_task_bytes * wave);
            }
            if (wave == 1) {
                flush_part(tasks[base]());
            } else {
                utility::threading::TaskGroup<EncodedTextures> pending(pool, wave);
                for (size_t i = 0; i < wave; ++i) {
                    pending.submit(std::move(tasks[base + i]));
                }
                for (size_t i = 0; i < pending.size(); ++i) {
                    flush_part(pending.get(i));
                }
            }
        }
        pinned_chunks.clear();
    }

    if (degree && !order.empty()) {
        auto& logger = utility::logger();
        const auto sh_name = "SH" + std::to_string(degree);
        auto elapsed = logger.time("SOG encoding " + sh_name);
        const size_t coefficients = splat::SH_COUNTS[degree] / 3;
        auto clustering_time = logger.time("SOG " + sh_name + " clustering");
        auto clustering =
            palette_size
                ? spatial::k_means(spatial::FeatureView(data, degree), std::min(palette_size, data.size()))
                : spatial::cluster_sh_to_color_error(data, palette_cap, color_error, degree);
        clustering_time.finish();
        if (overlap_tasks) {
            for (size_t i = 0; i < overlap_tasks->size(); ++i) {
                flush_part(overlap_tasks->get(i));
            }
            overlap_tasks.reset();
            overlap_reservation.release();
            pinned_chunks.clear();
        }
        auto quantized = spatial::quantize_1d(clustering.centroids);
        const size_t centroid_count = static_cast<size_t>(clustering.centroids.rows());
        clustering.centroids.resize(0, 0);
        const auto texture_width = static_cast<uint32_t>(64 * coefficients);
        const auto texture_height = static_cast<uint32_t>((centroid_count + 63) / 64);
        const size_t centroids_bytes = static_cast<size_t>(texture_width) * texture_height * 4;

        auto encode_centroids = [&]() -> Bytes {
            Bytes centroids(centroids_bytes, std::byte { 255 });
            for (size_t i = 0; i < centroid_count; ++i) {
                for (size_t j = 0; j < coefficients; ++j) {
                    for (size_t c = 0; c < 3; ++c) {
                        centroids[(i * coefficients + j) * 4 + c] =
                            static_cast<std::byte>(quantized.labels(i, c * coefficients + j));
                    }
                }
            }
            return codec::encode_webp(centroids, texture_width, texture_height);
        };
        auto encode_labels = [&]() -> Bytes {
            Bytes pixels(image_size, std::byte { 255 });
            for (size_t i = 0; i < order.size(); ++i) {
                const auto label = clustering.labels[order[i]];
                pixels[i * 4] = static_cast<std::byte>(label & 255);
                pixels[i * 4 + 1] = static_cast<std::byte>((label >> 8) & 255);
                pixels[i * 4 + 2] = version == 3 ? static_cast<std::byte>((label >> 16) & 255) : std::byte { 0 };
            }
            return codec::encode_webp(pixels, width, height);
        };

        if (texture_workers >= 2) {
            storage::ScopedReservation sh_reservation;
            if (constrained) {
                sh_reservation = cache->budget().reserve_compute(
                    static_cast<uint64_t>(centroids_bytes) + static_cast<uint64_t>(image_size)
                );
            }
            utility::threading::TaskGroup<Bytes> sh_tasks(pool, 2);
            sh_tasks.submit(encode_centroids);
            sh_tasks.submit(encode_labels);
            writer.add_entry("shN_centroids.webp", sh_tasks.get(0));
            writer.add_entry("shN_labels.webp", sh_tasks.get(1));
        } else {
            {
                storage::ScopedReservation res =
                    constrained ? cache->budget().reserve_compute(centroids_bytes) : storage::ScopedReservation {};
                writer.add_entry("shN_centroids.webp", encode_centroids());
            }
            {
                storage::ScopedReservation res =
                    constrained ? cache->budget().reserve_compute(image_size) : storage::ScopedReservation {};
                writer.add_entry("shN_labels.webp", encode_labels());
            }
        }
        meta["shN"] = {
            { "count", centroid_count },
            { "bands", degree },
            { "codebook", quantized.centroids },
            { "files", { "shN_centroids.webp", "shN_labels.webp" } },
        };
    }

    const auto text = meta.dump();
    writer.add_entry("meta.json", std::as_bytes(std::span(text)));
    writer.finish();
}

export class SogFile final : public IFile {
public:
    explicit SogFile(
        int32_t version = 2, size_t palette_size = 0, double color_error = FileOptions::default_color_error
    )
        : version_(version == 3 ? 3 : 2), palette_size_(std::min(palette_size, palette_limit(this->version_))),
          color_error_(std::isfinite(color_error) && color_error > 0 ? color_error : FileOptions::default_color_error) {
    }

    std::string_view name() const noexcept override { return "SOG"; }
    uint32_t max_sh_degree() const noexcept override { return sog_max_sh_degree(this->version_); }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
        Resources resources(path, ".sog");
        return read_sog_resources(resources, max_sh_degree);
    }

    void write(
        const std::filesystem::path& path, const splat::Splat& data, std::span<const uint32_t> indices
    ) const override {
        const RowOrder order(data, indices);
        const auto [width, height] = codec::texture_size(order.size());
        if (width > codec::MAX_WEBP_DIMENSION || height > codec::MAX_WEBP_DIMENSION) {
            throw std::runtime_error("SOG texture dimensions exceed WebP 16383x16383 limit");
        }
        ZipStreamWriter writer(path);
        write_sog_to_zip(
            data, order, this->version_, this->palette_size_, this->color_error_, this->max_sh_degree(),
            palette_limit(this->version_), width, height, writer
        );
    }

    bool requires_gpu() const noexcept override { return true; }
    bool preserve_bundle_order() const noexcept override { return true; }

private:
    static constexpr size_t palette_limit(int32_t version) { return version == 3 ? 262144 : 65536; }
    int32_t version_;
    size_t palette_size_;
    double color_error_;
};
} // namespace splat_transform::io
