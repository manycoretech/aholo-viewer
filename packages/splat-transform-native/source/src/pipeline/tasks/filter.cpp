#include <pipeline/tasks/filter.h>
#include "pipeline/data_support.h"
#include <spatial/features.h>
#include <utility/logger.h>
#include <voxel/voxel.h>
#include <algorithm>
#include <array>
#include <concepts>

namespace splat_transform::pipeline {
namespace {
using io::Json;
enum class FilterMode {
    Box,
    Sphere,
    Cluster,
    Floaters
};
constexpr std::array<std::string_view, 4> names { "box", "sphere", "cluster", "floaters" };

ComputeBackend filter_backend(const Json& config, ComputeBackend default_backend) {
    return parse_compute_backend(config, default_backend, "Filter");
}
FilterMode filter_mode(const Json& config) {
    return parse_enum<FilterMode>(
        config.at("mode"), names, "Filter mode must be box, sphere, cluster, floaters, or 0 through 3"
    );
}
const Json& options(const Json& config, FilterMode p) {
    static const Json empty = Json::object();
    auto found = config.find(names[static_cast<size_t>(p)]);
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
    splat_transform::detail::parallel_pages(pages, per_worker_bytes, [&](size_t page) {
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
    return splat_transform::detail::merge_page_selections(per_page);
}
} // namespace

void FilterTask::exec(const Json& config, TaskContext& context) const {
    const auto backend = filter_backend(config, context.default_backend);
    const auto p = filter_mode(config);
    const auto& obj = options(config, p);
    const auto& source = *context.splat_ptr(config);
    const auto count = source.size();
    if ((p == FilterMode::Box && (!obj.contains("min") || !obj.contains("max"))) ||
        (p == FilterMode::Sphere && (!obj.contains("center") || !obj.contains("radius")))) {
        context.set(config, context.input(config));
        utility::logger().info(
            "Filter ", names[static_cast<size_t>(p)], ": missing region parameters, passing input through"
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
        "Filter ", names[static_cast<size_t>(p)], ": kept ", selected.size(), " / ", count, " Gaussians"
    );
}
} // namespace splat_transform::pipeline
