export module splat_transform.pipeline.modify;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.spatial;
import splat_transform.io;
import splat_transform.pipeline.context;

namespace splat_transform::pipeline {
Eigen::Matrix4f matrix(const io::Json& value, bool row_major) {
    Eigen::Matrix4f result = Eigen::Matrix4f::Identity();
    if (value.is_null()) {
        return result;
    }
    const auto elements = value.get<std::array<float, 16>>();
    for (size_t row = 0; row < 4; ++row) {
        for (size_t column = 0; column < 4; ++column) {
            result(row, column) = elements[row_major ? row * 4 + column : column * 4 + row];
        }
    }
    return result;
}

std::pair<bool, bool> transform(splat::Splat& data, std::span<const uint32_t> indices, const Eigen::Matrix4f& matrix) {
    if (matrix == Eigen::Matrix4f::Identity()) {
        return { false, false };
    }
    Eigen::Vector3f scale;
    for (int32_t c = 0; c < 3; ++c) {
        scale[c] = matrix.block<3, 1>(0, c).norm();
    }
    if (matrix.determinant() < 0) {
        scale.x() = -scale.x();
    }
    if ((scale.array() == 0).any()) {
        throw std::runtime_error("Singular splat transform");
    }
    Eigen::Matrix3f rotation;
    for (int32_t c = 0; c < 3; ++c) {
        rotation.col(c) = matrix.block<3, 1>(0, c) / scale[c];
    }
    const Eigen::Quaternionf quaternion = Eigen::Quaternionf(rotation).normalized();
    const bool rotate = quaternion.coeffs() != Eigen::Quaternionf::Identity().coeffs();
    const bool resize = scale != Eigen::Vector3f::Ones();
    if (indices.empty()) {
        return { resize, rotate };
    }
    // Group indices stably by page so each Splat page is pinned at most once.
    std::vector<uint32_t> ordered;
    std::span<const uint32_t> active = indices;
    const auto page_of = [](uint32_t index) noexcept { return index >> splat::Splat::PAGE_SHIFT; };
    if (!std::ranges::is_sorted(indices, {}, page_of)) {
        ordered.assign(indices.begin(), indices.end());
        std::ranges::stable_sort(ordered, {}, page_of);
        active = ordered;
    }

    const uint32_t geom_mask = splat::ColHot | ((resize || rotate) ? splat::ColShape : splat::ColNone);
    for (size_t pos = 0; pos < active.size();) {
        const size_t page = static_cast<size_t>(active[pos]) >> splat::Splat::PAGE_SHIFT;
        auto view = data.pin_write_chunk(page, geom_mask, false, storage::PinHint::Streaming);
        auto x = view.x(), y = view.y(), z = view.z();
        auto sx = view.scale_x(), sy = view.scale_y(), sz = view.scale_z();
        auto qx = view.quat_x(), qy = view.quat_y(), qz = view.quat_z(), qw = view.quat_w();
        while (pos < active.size() && (static_cast<size_t>(active[pos]) >> splat::Splat::PAGE_SHIFT) == page) {
            const size_t local = static_cast<size_t>(active[pos++]) & splat::Splat::PAGE_MASK;
            const Eigen::Vector4f center = matrix * Eigen::Vector4f(x[local], y[local], z[local], 1.0f);
            x[local] = center.x() / center.w();
            y[local] = center.y() / center.w();
            z[local] = center.z() / center.w();
            if (resize) {
                sx[local] *= scale.x();
                sy[local] *= scale.y();
                sz[local] *= scale.z();
            }
            if (rotate) {
                Eigen::Quaternionf q(qw[local], qx[local], qy[local], qz[local]);
                q = (quaternion * q).normalized();
                qx[local] = q.x();
                qy[local] = q.y();
                qz[local] = q.z();
                qw[local] = q.w();
            }
        }
    }

    if (rotate && data.sh_degree > 0) {
        const spatial::ShRotation sh_rotation(quaternion.toRotationMatrix());
        bool is_full_cloud = active.size() == data.size();
        if (is_full_cloud) {
            for (size_t i = 0; i < active.size(); ++i) {
                if (active[i] != static_cast<uint32_t>(i)) {
                    is_full_cloud = false;
                    break;
                }
            }
        }
        if (is_full_cloud) {
            sh_rotation.apply(data);
        } else {
            for (size_t pos = 0; pos < active.size();) {
                const size_t page = static_cast<size_t>(active[pos]) >> splat::Splat::PAGE_SHIFT;
                auto view = data.pin_write_chunk(page, splat::ColSH, false, storage::PinHint::Streaming);
                while (pos < active.size() && (static_cast<size_t>(active[pos]) >> splat::Splat::PAGE_SHIFT) == page) {
                    const size_t local = static_cast<size_t>(active[pos++]) & splat::Splat::PAGE_MASK;
                    sh_rotation.apply_rest(view.sh_row(local));
                }
            }
        }
    }
    return { resize, rotate };
}

export bool modify(splat::Splat& data, const io::Json& config, const PathResolver& resolver = PathResolver()) {
    std::array<std::optional<float>, 4> rgba;
    if (config.contains("rgba")) {
        const auto& value = config.at("rgba");
        if (value.is_array() && value.size() == rgba.size()) {
            for (size_t i = 0; i < rgba.size(); ++i) {
                if (!value[i].is_number()) {
                    throw std::runtime_error("Modify rgba must contain four finite float values");
                }
                auto v = value[i].get<float>();
                if (std::isfinite(v) && v >= 0.0f) {
                    rgba[i].emplace(v);
                }
            }
        } else if (value.is_object()) {
            std::array<float, 4> v = {
                value.value("r", std::numeric_limits<float>::quiet_NaN()),
                value.value("g", std::numeric_limits<float>::quiet_NaN()),
                value.value("b", std::numeric_limits<float>::quiet_NaN()),
                value.value("a", std::numeric_limits<float>::quiet_NaN()),
            };
            for (size_t i = 0; i < rgba.size(); ++i) {
                if (std::isfinite(v[i]) && v[i] >= 0.0f) {
                    rgba[i].emplace(v[i]);
                }
            }
        }
    }
    const auto max_sh_degree = config.value("maxShDegree", data.sh_degree);
    auto& logger = utility::logger();
    const auto paths = config.value("modifyPaths", std::vector<std::string>());
    if (paths.size() > data.block_counts.size()) {
        throw std::runtime_error("More modify files than input blocks");
    }
    bool geometry_changed = rgba[3].has_value();
    std::vector<bool> deleted(data.size(), false);
    for (size_t block = 0; block < paths.size(); ++block) {
        if (paths[block].empty()) {
            logger.info("modify[", block, "] is null, skip");
            continue;
        }
        const auto spec = io::read_json(resolver.resolve(paths[block]));
        const bool row_major = spec.value("isRowMatrix", true);
        const auto model = matrix(spec.value("transform", io::Json()), row_major);
        geometry_changed |= !model.isIdentity(0);
        const size_t offset = data.block_offsets[block], count = data.block_counts[block];
        std::vector<bool> used(count, false);
        const auto bitmap = spec.value("deletedIndices", std::vector<uint8_t>());
        size_t deleted_count = 0;
        for (size_t i = 0; i < bitmap.size(); ++i) {
            for (size_t bit = 0; bit < 8; ++bit) {
                const size_t index = i * 8 + bit;
                if (index < count && (bitmap[i] & (1u << bit))) {
                    used[index] = true;
                    deleted[offset + index] = true;
                    ++deleted_count;
                }
            }
        }
        const auto groups = spec.value("indicesTransform", io::Json::array());
        logger.info("modify[", block, "] offset=", offset, " groups=", groups.size(), " delete=", deleted_count);
        size_t group_index = 0;
        for (const auto& group : groups) {
            std::vector<uint32_t> indices;
            for (const auto& item : group.at("indices")) {
                const auto index = item.get<size_t>();
                if (index >= count) {
                    throw std::runtime_error("Modify index exceeds input block");
                }
                used[index] = true;
                indices.push_back(static_cast<uint32_t>(offset + index));
            }
            const Eigen::Matrix4f combined = matrix(group.at("transform"), row_major) * model;
            geometry_changed |= !combined.isIdentity(0);
            const auto [scale, rotate] = transform(data, indices, combined);
            logger.info(
                "group[", block, ':', group_index++, "] size=", indices.size(), " scale=", scale, " rotate=", rotate
            );
        }
        std::vector<uint32_t> remaining;
        for (size_t i = 0; i < count; ++i) {
            if (!used[i]) {
                remaining.push_back(static_cast<uint32_t>(offset + i));
            }
        }
        transform(data, remaining, model);
    }
    if (std::ranges::contains(deleted, true)) {
        geometry_changed = true;
        std::vector<uint32_t> remaining;
        for (size_t i = 0; i < data.size(); ++i) {
            if (!deleted[i]) {
                remaining.push_back(static_cast<uint32_t>(i));
            }
        }
        auto offsets = data.block_offsets;
        auto counts = data.block_counts;
        // Rebase each block onto the compacted sequence, retaining empty block slots.
        for (size_t block = 0; block < counts.size(); ++block) {
            const auto first = std::ranges::lower_bound(remaining, offsets[block]);
            const auto last = std::ranges::lower_bound(first, remaining.end(), offsets[block] + counts[block]);
            offsets[block] = static_cast<size_t>(first - remaining.begin());
            counts[block] = static_cast<size_t>(last - first);
        }
        logger.info("delete ", data.size() - remaining.size(), " splat");
        data = std::move(data).select(remaining);
        data.block_offsets = std::move(offsets);
        data.block_counts = std::move(counts);
    }
    const bool has_rgb = rgba[0].has_value() || rgba[1].has_value() || rgba[2].has_value();
    const bool has_alpha = rgba[3].has_value();
    if (has_rgb || has_alpha) {
        const uint32_t mask = (has_alpha ? splat::ColHot : splat::ColNone) | (has_rgb ? splat::ColColor : splat::ColNone);
        for (size_t page = 0; page < data.page_count(); ++page) {
            auto view = data.pin_write_chunk(page, mask, false, storage::PinHint::Streaming);
            if (rgba[0]) {
                std::ranges::fill(view.red(), *rgba[0]);
            }
            if (rgba[1]) {
                std::ranges::fill(view.green(), *rgba[1]);
            }
            if (rgba[2]) {
                std::ranges::fill(view.blue(), *rgba[2]);
            }
            if (rgba[3]) {
                std::ranges::fill(view.alpha(), *rgba[3]);
            }
        }
    }
    data.limit_sh_degree(max_sh_degree);
    return geometry_changed;
}

export class ModifyTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        auto data = context.splat_ptr(config);
        auto& logger = utility::logger();
        logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
        if (modify(*data, config, context.paths)) {
            context.geometry_changed(config);
        }
        context.set(config, std::move(data));
        logger.info("stored -> key=\"", config.at("output").get<std::string>(), '"');
    }
};
} // namespace splat_transform::pipeline
