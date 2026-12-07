#include <pipeline/tasks/skeleton_lod.h>
#include "pipeline/lod_support.h"
#include <utility/logger.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace splat_transform::pipeline {
using io::Json;
namespace {
constexpr std::array<size_t, 7> SUMMARY_ATTRIBUTES {
    static_cast<size_t>(splat::X),
    static_cast<size_t>(splat::Y),
    static_cast<size_t>(splat::Z),
    static_cast<size_t>(splat::Red),
    static_cast<size_t>(splat::Green),
    static_cast<size_t>(splat::Blue),
    static_cast<size_t>(splat::Alpha),
};

struct KeyedIndex {
    Eigen::Vector<int64_t, 3> key;
    uint32_t index;
};

struct GroupRange {
    size_t begin;
    size_t count;
    uint32_t first_index;
};

struct GroupSummary {
    size_t count = 0;
    std::array<float, SUMMARY_ATTRIBUTES.size()> sums {};
};

bool by_key(const KeyedIndex& left, const KeyedIndex& right) noexcept {
    for (int32_t c = 0; c < 3; ++c) {
        if (left.key[c] != right.key[c]) {
            return left.key[c] < right.key[c];
        }
    }
    return left.index < right.index;
}

Eigen::Vector<int64_t, 3> cell_key(
    const splat::Gaussian& point, const Eigen::Vector3f& origin, const Eigen::Vector3f& scale
) noexcept {
    Eigen::Vector<int64_t, 3> key;
    for (int32_t c = 0; c < 3; ++c) {
        key[c] = static_cast<int64_t>((point.attribute(static_cast<size_t>(c)) - origin[c]) * scale[c]);
    }
    return key;
}

void build_groups(std::vector<KeyedIndex>& keyed, std::vector<GroupRange>& groups) {
    std::ranges::sort(keyed, by_key);
    groups.clear();
    for (size_t begin = 0; begin < keyed.size();) {
        size_t end = begin + 1;
        while (end < keyed.size() && keyed[end].key == keyed[begin].key) {
            ++end;
        }
        groups.push_back({ begin, end - begin, keyed[begin].index });
        begin = end;
    }
}

GroupSummary summarize_indices(const splat::Splat& data, std::span<const uint32_t> indices) {
    GroupSummary summary { indices.size(), {} };
    for (auto index : indices) {
        const auto& point = data.gaussians[index];
        for (size_t k = 0; k < SUMMARY_ATTRIBUTES.size(); ++k) {
            summary.sums[k] += point.attribute(SUMMARY_ATTRIBUTES[k]);
        }
    }
    return summary;
}

GroupSummary summarize_keyed(const splat::Splat& data, std::span<const KeyedIndex> entries) {
    GroupSummary summary { entries.size(), {} };
    for (const auto& entry : entries) {
        const auto& point = data.gaussians[entry.index];
        for (size_t k = 0; k < SUMMARY_ATTRIBUTES.size(); ++k) {
            summary.sums[k] += point.attribute(SUMMARY_ATTRIBUTES[k]);
        }
    }
    return summary;
}

splat::Splat skeleton(const splat::Splat& data, const Json& config) {
    const size_t target = target_count(data, config, 0.1f, 85000);
    if (!target || !data.size()) {
        return splat::Splat(0, 0);
    }
    const Eigen::Vector3f origin = splat::bounds(data).min();
    const Eigen::Vector3f coarse_scale(50, 50, 50);
    std::vector<KeyedIndex> keyed(data.size());
    for (size_t index = 0; index < data.size(); ++index) {
        keyed[index] = { cell_key(data.gaussians[index], origin, coarse_scale), static_cast<uint32_t>(index) };
    }
    std::vector<GroupRange> groups;
    build_groups(keyed, groups);
    std::vector<uint32_t> packed(keyed.size());
    for (size_t i = 0; i < keyed.size(); ++i) {
        packed[i] = keyed[i].index;
    }
    std::vector<KeyedIndex>().swap(keyed);
    std::ranges::sort(groups, {}, &GroupRange::first_index);

    float ratio = 0;
    for (const auto& block : groups) {
        ratio += std::pow(static_cast<float>(block.count), 1.3f);
    }
    ratio /= target * 0.1f;

    std::vector<GroupSummary> merged;
    merged.reserve(groups.size());
    std::vector<KeyedIndex> sub_keyed;
    std::vector<GroupRange> subgroups;
    for (const auto& block : groups) {
        const auto block_indices = std::span<const uint32_t>(packed).subspan(block.begin, block.count);
        const size_t size = std::max<size_t>(
            1, static_cast<size_t>(std::ceil(std::pow(static_cast<float>(block.count), 1.3f) / ratio))
        );
        if (size == 1) {
            merged.push_back(summarize_indices(data, block_indices));
            continue;
        }
        const auto box = splat::bounds(data, block_indices);
        const float count = std::ceil(std::cbrt(static_cast<float>(size)));
        const Eigen::Vector3f scale = count / box.sizes().array().max(1e-9f);
        sub_keyed.resize(block_indices.size());
        for (size_t i = 0; i < block_indices.size(); ++i) {
            const uint32_t index = block_indices[i];
            sub_keyed[i] = { cell_key(data.gaussians[index], box.min(), scale), index };
        }
        build_groups(sub_keyed, subgroups);
        if (subgroups.size() > size) {
            std::ranges::sort(subgroups, [](const GroupRange& left, const GroupRange& right) {
                return left.count != right.count ? left.count > right.count : left.first_index < right.first_index;
            });
            subgroups.resize(size);
        } else {
            std::ranges::sort(subgroups, {}, &GroupRange::first_index);
        }
        for (const auto& subgroup : subgroups) {
            merged.push_back(
                summarize_keyed(data, std::span<const KeyedIndex>(sub_keyed).subspan(subgroup.begin, subgroup.count))
            );
        }
    }
    if (merged.size() > target) {
        std::ranges::stable_sort(merged, std::ranges::greater {}, &GroupSummary::count);
        merged.resize(target);
    }
    splat::Splat output(merged.size(), 0);
    for (size_t i = 0; i < merged.size(); ++i) {
        output.gaussians[i].attribute(splat::ScaleX) = output.gaussians[i].attribute(splat::ScaleZ) = 0.005f;
        output.gaussians[i].attribute(splat::QuatW) = 1;
        // Preserve the existing loading-LOD data layout, including its zero Y scale.
        for (size_t k = 0; k < SUMMARY_ATTRIBUTES.size(); ++k) {
            output.gaussians[i].attribute(SUMMARY_ATTRIBUTES[k]) =
                static_cast<float>(merged[i].sums[k] / merged[i].count);
        }
    }
    return output;
}
} // namespace
void SkeletonLodTask::exec(const Json& config, TaskContext& context) const {
    auto& logger = utility::logger();
    logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
    context.set(config, std::make_shared<splat::Splat>(skeleton(*context.splat_ptr(config), config)), false);
    logger.info("stored -> key=\"", config.at("output").get<std::string>(), '"');
}
} // namespace splat_transform::pipeline
