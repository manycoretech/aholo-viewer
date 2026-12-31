export module splat_transform.pipeline.tasks_data;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.codec;
import splat_transform.io;
import splat_transform.voxel;
import splat_transform.pipeline.context;

namespace splat_transform::pipeline {
using io::Json;

enum class FilterMode {
    Box,
    Sphere,
    Cluster,
    Floaters
};
inline constexpr std::array<std::string_view, 4> FILTER_NAMES { "box", "sphere", "cluster", "floaters" };

voxel::BackendType filter_backend(const Json& config, voxel::BackendType default_backend) {
    return parse_compute_backend(config, default_backend, "Filter");
}

FilterMode filter_mode(const Json& config) {
    return parse_enum<FilterMode>(
        config.at("mode"), FILTER_NAMES, "Filter mode must be box, sphere, cluster, floaters, or 0 through 3"
    );
}

const Json& filter_options(const Json& config, FilterMode p) {
    static const Json empty = Json::object();
    auto found = config.find(FILTER_NAMES[std::to_underlying(p)]);
    if (found == config.end() || !found->is_object()) {
        return empty;
    }
    return *found;
}

voxel::GridSpec grid_spec(FilterMode p, const Json& obj) {
    const bool cluster = p == FilterMode::Cluster;
    const float resolution = obj.value("voxelResolution", cluster ? 1.0f : 0.05f);
    const float opacity = obj.value("opacityCutoff", cluster ? 0.999f : 0.1f);
    return { resolution, opacity };
}

template<std::predicate<float, float, float> Predicate>
std::vector<uint32_t> select_hot_pages(const splat::Splat& source, Predicate&& keep) {
    const size_t pages = source.page_count();
    if (!pages) {
        return {};
    }
    std::vector<std::vector<uint32_t>> per_page(pages);
    const uint64_t per_worker_bytes = static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * 16;
    storage::parallel_pages(pages, per_worker_bytes, [&](size_t page) {
        auto hot = source.pin_read_chunk(page, splat::ColHot, storage::PinHint::Streaming);
        const auto x = hot.x(), y = hot.y(), z = hot.z();
        const size_t base = hot.start_row();
        auto& out = per_page[page];
        for (size_t i = 0; i < hot.count(); ++i) {
            if (keep(x[i], y[i], z[i])) {
                out.push_back(static_cast<uint32_t>(base + i));
            }
        }
    });
    return storage::merge_page_selections(per_page);
}

std::vector<uint32_t> load_indices(const Json& config, const PathResolver& paths) {
    if (config.contains("indices") == config.contains("indicesPath")) {
        throw std::runtime_error("Select requires exactly one of indices and indicesPath");
    }
    if (config.contains("indices")) {
        return config.at("indices").get<std::vector<uint32_t>>();
    }
    const auto path = paths.resolve(config.at("indicesPath").get<std::string>());
    if (path.extension() == ".json") {
        const auto value = io::read_json(path);
        return (value.is_array() ? value : value.at("indices")).get<std::vector<uint32_t>>();
    }
    auto bytes = io::read_bytes(path);
    if (path.extension() == ".zst") {
        bytes = codec::zstd_decompress(bytes);
    }
    if (bytes.size() % sizeof(uint32_t)) {
        throw std::runtime_error("Select indicesPath byte length must be a multiple of 4");
    }
    const size_t count = bytes.size() / sizeof(uint32_t);
    std::vector<uint32_t> result(count);
    if constexpr (std::endian::native == std::endian::little) {
        if (count) {
            std::memcpy(result.data(), bytes.data(), bytes.size());
        }
    } else {
        io::ByteReader reader(bytes);
        for (auto& value : result) {
            value = reader.read<uint32_t>();
        }
    }
    io::Bytes().swap(bytes);
    return result;
}

void apply_partition_replacements(
    const splat::Splat& patch, splat::Splat& dst, std::span<const std::pair<uint32_t, uint32_t>> replacements,
    uint32_t mask
) {
    if (replacements.empty()) {
        return;
    }
    const size_t sh_count = dst.sh_count();
    if (mask == splat::ColSH && sh_count == 0) {
        return;
    }
    size_t cached_src_page = std::numeric_limits<size_t>::max();
    splat::SplatChunkReadView src_view;
    for (size_t pos = 0; pos < replacements.size();) {
        const size_t d_page = static_cast<size_t>(replacements[pos].first) >> splat::Splat::PAGE_SHIFT;
        auto dst_view = dst.pin_write_chunk(d_page, mask, false, storage::PinHint::Streaming);
        while (pos < replacements.size() &&
               (static_cast<size_t>(replacements[pos].first) >> splat::Splat::PAGE_SHIFT) == d_page) {
            const size_t d_off = static_cast<size_t>(replacements[pos].first) & splat::Splat::PAGE_MASK;
            const size_t s_row = static_cast<size_t>(replacements[pos].second);
            const size_t s_page = s_row >> splat::Splat::PAGE_SHIFT;
            const size_t s_off = s_row & splat::Splat::PAGE_MASK;
            if (s_page != cached_src_page) {
                src_view = patch.pin_read_chunk(s_page, mask, storage::PinHint::Streaming);
                cached_src_page = s_page;
            }
            if (mask == splat::ColHot) {
                dst_view.x()[d_off] = src_view.x()[s_off];
                dst_view.y()[d_off] = src_view.y()[s_off];
                dst_view.z()[d_off] = src_view.z()[s_off];
                dst_view.alpha()[d_off] = src_view.alpha()[s_off];
            } else if (mask == splat::ColShape) {
                dst_view.scale_x()[d_off] = src_view.scale_x()[s_off];
                dst_view.scale_y()[d_off] = src_view.scale_y()[s_off];
                dst_view.scale_z()[d_off] = src_view.scale_z()[s_off];
                dst_view.quat_x()[d_off] = src_view.quat_x()[s_off];
                dst_view.quat_y()[d_off] = src_view.quat_y()[s_off];
                dst_view.quat_z()[d_off] = src_view.quat_z()[s_off];
                dst_view.quat_w()[d_off] = src_view.quat_w()[s_off];
            } else if (mask == splat::ColColor) {
                dst_view.red()[d_off] = src_view.red()[s_off];
                dst_view.green()[d_off] = src_view.green()[s_off];
                dst_view.blue()[d_off] = src_view.blue()[s_off];
            } else if (mask == splat::ColSH) {
                std::copy_n(src_view.sh_row(s_off).data(), sh_count, dst_view.sh_row(d_off).data());
            }
            ++pos;
        }
    }
}

voxel::BackendType voxel_backend_type(const Json& config, voxel::BackendType default_backend) {
    return parse_compute_backend(config, default_backend, "Voxel");
}

voxel::Options voxel_options(const Json& config, voxel::BackendType default_backend) {
    voxel::Options options;
    options.backend = voxel_backend_type(config, default_backend);
    if (config.contains("compression")) {
        constexpr std::array<std::string_view, 3> NAMES { "none", "gzip", "zstd" };
        options.compression =
            parse_enum<voxel::Compression>(config.at("compression"), NAMES, "Invalid voxel compression");
    }
    if (config.contains("nodeEncoding")) {
        constexpr std::array<std::string_view, 2> NAMES { "raw", "compact" };
        options.node_encoding =
            parse_enum<voxel::NodeEncoding>(config.at("nodeEncoding"), NAMES, "Invalid voxel nodeEncoding");
    }
    const auto shape = config.value("collisionMesh", Json(false));
    if (shape == true || shape == "smooth") {
        options.collision_mesh = voxel::CollisionMesh::Smooth;
    } else if (shape == "faces") {
        options.collision_mesh = voxel::CollisionMesh::Faces;
    } else if (shape != false) {
        throw std::runtime_error("collisionMesh must be true, false, faces, or smooth");
    }
    options.voxel_resolution = config.value("voxelResolution", options.voxel_resolution);
    options.opacity_cutoff = config.value("opacityCutoff", options.opacity_cutoff);
    if (config.contains("box")) {
        const auto& box = config.at("box");
        options.box = { read_vector3(box.at("minCorner")), read_vector3(box.at("maxCorner")) };
    }
    const auto automatic = config.value("autoDenseBox", Json(true));
    if (automatic == false) {
        options.auto_dense_box.reset();
    } else if (automatic.is_object()) {
        auto& dense = *options.auto_dense_box;
        dense.minimum_axis_inflation = automatic.value("minimumAxisInflation", dense.minimum_axis_inflation);
        dense.minimum_volume_inflation = automatic.value("minimumVolumeInflation", dense.minimum_volume_inflation);
        dense.target_center_keep_ratio = automatic.value("targetCenterKeepRatio", dense.target_center_keep_ratio);
        dense.minimum_center_keep_ratio = automatic.value("minimumCenterKeepRatio", dense.minimum_center_keep_ratio);
    }
    const auto filter = config.value("filterCluster", Json(true));
    if (filter == false) {
        options.filter_cluster.reset();
    } else if (filter.is_object()) {
        auto& cluster = *options.filter_cluster;
        cluster.voxel_resolution = filter.value("voxelResolution", cluster.voxel_resolution);
        cluster.opacity_cutoff = filter.value("opacityCutoff", cluster.opacity_cutoff);
        cluster.min_contribution = filter.value("minContribution", cluster.min_contribution);
        if (filter.contains("seed")) {
            cluster.seed = read_vector3(filter.at("seed"));
        }
    }
    auto& navigation = options.navigation;
    navigation.floor_fill = config.value("floorFill", navigation.floor_fill);
    navigation.floor_dilation = config.value("floorFillDilation", navigation.floor_dilation);
    navigation.exterior_radius = config.value("navExteriorRadius", navigation.exterior_radius);
    if (config.contains("navSeed")) {
        navigation.seed = read_vector3(config.at("navSeed"));
    }
    if (config.contains("navCapsule")) {
        navigation.capsule_height = config.at("navCapsule").at("height").get<float>();
        navigation.capsule_radius = config.at("navCapsule").at("radius").get<float>();
    }
    return options;
}

export class FilterTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto backend = filter_backend(config, context.default_backend);
        const auto p = filter_mode(config);
        const auto& obj = filter_options(config, p);
        const auto& source = *context.splat_ptr(config);
        const auto count = source.size();
        if ((p == FilterMode::Box && (!obj.contains("min") || !obj.contains("max"))) ||
            (p == FilterMode::Sphere && (!obj.contains("center") || !obj.contains("radius")))) {
            context.set(config, context.input(config));
            utility::logger().info(
                "Filter ", FILTER_NAMES[std::to_underlying(p)], ": missing region parameters, passing input through"
            );
            return;
        }
        std::vector<uint32_t> selected;
        if (p == FilterMode::Box) {
            const Eigen::AlignedBox3f box { read_vector3(obj.at("min")), read_vector3(obj.at("max")) };
            selected = select_hot_pages(source, [&](float x, float y, float z) {
                return box.contains(Eigen::Vector3f(x, y, z));
            });
        } else if (p == FilterMode::Sphere) {
            const Eigen::Vector3f center = read_vector3(obj.at("center"));
            const float radius = obj.at("radius").get<float>();
            const float radius_squared = radius * radius;
            selected = select_hot_pages(source, [&](float x, float y, float z) {
                return (Eigen::Vector3f(x, y, z) - center).squaredNorm() < radius_squared;
            });
        } else {
            const bool cluster = p == FilterMode::Cluster;
            const auto spec = grid_spec(p, obj);
            const float min_contribution = obj.value("minContribution", cluster ? 0.1f : 0.004f);
            if (count) {
                auto grid = context.find_grid(config, spec);
                const bool reused = grid != nullptr;
                if (!grid) {
                    grid = &context.store_grid(config, voxel::generate_occupancy(source, spec, backend));
                }
                utility::logger().info(
                    "Filter ", reused ? "reusing" : "generating",
                    " occupancy: voxelResolution=", grid->spec.voxel_resolution, ", requested=", spec.voxel_resolution,
                    ", opacityCutoff=", grid->spec.opacity_cutoff
                );
                selected = voxel::filter_indices(source, *grid, min_contribution, cluster);
            }
        }
        auto result = std::make_shared<splat::Splat>(context.select_splat(config, selected));
        single_block(*result);
        context.set(config, std::move(result));
        utility::logger().info(
            "Filter ", FILTER_NAMES[std::to_underlying(p)], ": kept ", selected.size(), " / ", count, " Gaussians"
        );
    }
};

export class SelectTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto output = config.at("output").get<std::string>();
        const size_t source_count = context.splat_ptr(config)->size();
        const auto indices = load_indices(config, context.paths);
        for (uint32_t index : indices) {
            if (index >= source_count) {
                throw std::out_of_range("Select index out of range");
            }
        }
        auto reservation = storage::TieredCache::current()->budget().reserve_compute(
            static_cast<uint64_t>(indices.size()) * sizeof(uint32_t)
        );
        auto result = std::make_shared<splat::Splat>(context.select_splat(config, indices));
        single_block(*result);
        const auto count = result->size();
        context.set(config, std::move(result));
        utility::logger().info("selected -> key=\"", output, "\" count=", count);
    }
};

export class ReplaceAppendTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto output = config.at("output").get<std::string>();
        const auto& source_ref = *context.splat_ptr(config);
        const auto patch_config = Json { { "input", config.at("patch") } };
        const SplatPtr kept_patch = context.splat_ptr(patch_config);
        const auto& patch_ref = *kept_patch;
        if (source_ref.sh_degree != patch_ref.sh_degree) {
            throw std::runtime_error("ReplaceAppend source and patch SH degrees must match");
        }
        const auto indices = config.at("sourceIndices").get<std::vector<uint32_t>>();
        if (indices.size() > patch_ref.size()) {
            throw std::runtime_error("ReplaceAppend sourceIndices length exceeds patch count");
        }
        const size_t source_count = source_ref.size();
        for (uint32_t idx : indices) {
            if (idx >= source_count) {
                throw std::out_of_range("ReplaceAppend sourceIndices entry out of range");
            }
        }
        const size_t appended = patch_ref.size() - indices.size();
        const bool same_cloud = (&source_ref == kept_patch.get());
        splat::Splat result;
        if (same_cloud) {
            // Zero-copy COW clone so reading from kept_patch while mutating result stays isolated.
            result = source_ref;
        } else {
            result = context.take_splat(config);
        }
        result.resize(source_count + appended);

        // Sort replacements stably by destination row so each page is pinned once, keeping last-writer-wins on duplicates.
        std::vector<std::pair<uint32_t, uint32_t>> replacements;
        replacements.reserve(indices.size());
        for (const auto [i, dst_idx] : std::views::enumerate(indices)) {
            replacements.emplace_back(dst_idx, static_cast<uint32_t>(i));
        }
        std::ranges::stable_sort(replacements, {}, &std::pair<uint32_t, uint32_t>::first);
        // Deduplicate consecutive identical destination rows keeping the last (latest in sourceIndices).
        if (!replacements.empty()) {
            size_t write = 0;
            for (size_t read = 0; read < replacements.size(); ++read) {
                if (read + 1 == replacements.size() || replacements[read + 1].first != replacements[read].first) {
                    replacements[write++] = replacements[read];
                }
            }
            replacements.resize(write);
        }

        for (uint32_t mask : { splat::ColHot, splat::ColShape, splat::ColColor, splat::ColSH }) {
            apply_partition_replacements(*kept_patch, result, replacements, mask);
            copy_partition_range(*kept_patch, indices.size(), result, source_count, appended, mask);
        }

        single_block(result);
        context.set(config, std::make_shared<splat::Splat>(std::move(result)), false);
        utility::logger().info(
            "replace-append stored -> key=\"", output, "\" source=", source_count, " replace=", indices.size(),
            " append=", appended
        );
    }
};

export class VoxelTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto options = voxel_options(config, context.default_backend);
        const auto& data = *context.splat_ptr(config);
        const auto output = context.paths.resolve(config.at("output").get<std::string>());
        auto& logger = utility::logger();
        logger.info("writing voxel -> dir=\"", output.string(), "\" count=", data.size(), " SH=", data.sh_degree);
        voxel::write(data, output, options, [&](voxel::Occupancy&& grid) {
            context.store_grid(config, std::move(grid));
        });
        context.record_voxel(config);
        logger.info("voxelizing done");
    }

    bool requires_gpu(const io::Json& config, const TaskContext& context) const override {
        return voxel::requires_gpu(voxel_backend_type(config, context.default_backend));
    }
};
} // namespace splat_transform::pipeline
