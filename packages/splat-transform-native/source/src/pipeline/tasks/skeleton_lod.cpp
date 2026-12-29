#include <pipeline/tasks/skeleton_lod.h>
#include "pipeline/lod_support.h"
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <utility/radix_sort.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace splat_transform::pipeline {
using io::Json;
namespace {
template<std::signed_integral Coord>
struct KeyedIndex {
    std::array<Coord, 3> key;
    uint32_t index;
};
static_assert(sizeof(KeyedIndex<int32_t>) == 16);

struct GroupRange {
    size_t begin;
    size_t count;
    uint32_t first_index;
};

struct GroupSummary {
    size_t count = 0;
    // Order: X, Y, Z, Red, Green, Blue, Alpha
    std::array<double, 7> sums {};
};

template<std::signed_integral Coord>
bool by_key(const KeyedIndex<Coord>& left, const KeyedIndex<Coord>& right) noexcept {
    if (left.key != right.key) {
        return left.key < right.key;
    }
    return left.index < right.index;
}

template<std::signed_integral Coord>
void build_groups(std::vector<KeyedIndex<Coord>>& keyed, std::vector<GroupRange>& groups) {
    if (keyed.size() < 256) {
        std::ranges::sort(keyed, by_key<Coord>);
    } else {
        // Callers populate `keyed` in ascending `index` order, so stable LSD radix sort over
        // key[2], key[1], key[0] preserves exact ascending `index` tie-breaking (and skips
        // constant-digit passes automatically).
        auto scratch_reservation = storage::TieredCache::current()->budget().reserve_compute(
            static_cast<uint64_t>(keyed.size()) * sizeof(KeyedIndex<Coord>)
        );
        auto scratch = std::make_unique_for_overwrite<KeyedIndex<Coord>[]>(keyed.size());
        std::span<KeyedIndex<Coord>> cur(keyed);
        std::span<KeyedIndex<Coord>> alt(scratch.get(), keyed.size());
        for (int axis = 2; axis >= 0; --axis) {
            auto sorted = utility::radix_sort(cur, alt, [axis](const KeyedIndex<Coord>& entry) noexcept {
                if constexpr (std::is_same_v<Coord, int32_t>) {
                    return utility::int32_to_sortable_key(entry.key[axis]);
                } else {
                    return utility::int64_to_sortable_key(entry.key[axis]);
                }
            });
            if (sorted.data() != cur.data()) {
                std::swap(cur, alt);
            }
        }
        if (cur.data() != keyed.data()) {
            std::copy(cur.begin(), cur.end(), keyed.begin());
        }
    }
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

bool fits_int32_keys(
    const Eigen::AlignedBox3f& box, const Eigen::Vector3f& origin, const Eigen::Vector3f& scale
) noexcept {
    if (!box.min().allFinite() || !box.max().allFinite() || !origin.allFinite() || !scale.allFinite()) {
        return false;
    }
    constexpr double LIMIT = 2000000000.0;
    for (int32_t c = 0; c < 3; ++c) {
        const double lo = (static_cast<double>(box.min()[c]) - origin[c]) * scale[c];
        const double hi = (static_cast<double>(box.max()[c]) - origin[c]) * scale[c];
        if (!std::isfinite(lo) || !std::isfinite(hi) || std::abs(lo) > LIMIT || std::abs(hi) > LIMIT) {
            return false;
        }
    }
    return true;
}

struct SummaryReader {
    const splat::Splat* data = nullptr;
    size_t cached_page = std::numeric_limits<size_t>::max();
    splat::SplatChunkReadView chunk;

    void accumulate(uint32_t index, GroupSummary& summary) {
        const size_t page = static_cast<size_t>(index) >> splat::Splat::PAGE_SHIFT;
        const size_t local = static_cast<size_t>(index) & splat::Splat::PAGE_MASK;
        if (page != this->cached_page) {
            this->chunk =
                this->data->pin_read_chunk(page, splat::ColHot | splat::ColColor, storage::PinHint::Streaming);
            this->cached_page = page;
        }
        summary.sums[0] += this->chunk.x()[local];
        summary.sums[1] += this->chunk.y()[local];
        summary.sums[2] += this->chunk.z()[local];
        summary.sums[3] += this->chunk.red()[local];
        summary.sums[4] += this->chunk.green()[local];
        summary.sums[5] += this->chunk.blue()[local];
        summary.sums[6] += this->chunk.alpha()[local];
    }
};

GroupSummary summarize_indices(SummaryReader& reader, std::span<const uint32_t> indices) {
    GroupSummary summary { indices.size(), {} };
    for (auto index : indices) {
        reader.accumulate(index, summary);
    }
    return summary;
}

template<std::signed_integral Coord>
GroupSummary summarize_keyed(SummaryReader& reader, std::span<const KeyedIndex<Coord>> entries) {
    GroupSummary summary { entries.size(), {} };
    for (const auto& entry : entries) {
        reader.accumulate(entry.index, summary);
    }
    return summary;
}

template<std::signed_integral Coord>
std::pair<std::vector<uint32_t>, std::vector<GroupRange>> build_coarse_groups(
    const splat::Splat& data, const Eigen::Vector3f& origin, const Eigen::Vector3f& coarse_scale
) {
    const size_t n = data.size();
    auto cache = storage::TieredCache::current();
    auto reservation = cache->budget().reserve_compute(
        static_cast<uint64_t>(n) * (sizeof(KeyedIndex<Coord>) + sizeof(uint32_t))
    );
    std::vector<KeyedIndex<Coord>> keyed(n);
    for (size_t page = 0; page < data.page_count(); ++page) {
        auto hot = data.pin_read_chunk(page, splat::ColHot, storage::PinHint::Streaming);
        const auto x = hot.x(), y = hot.y(), z = hot.z();
        const size_t base = hot.start_row();
        for (size_t i = 0; i < hot.count(); ++i) {
            keyed[base + i] = {
                { static_cast<Coord>((x[i] - origin.x()) * coarse_scale.x()),
                    static_cast<Coord>((y[i] - origin.y()) * coarse_scale.y()),
                    static_cast<Coord>((z[i] - origin.z()) * coarse_scale.z()) },
                static_cast<uint32_t>(base + i)
            };
        }
    }
    std::vector<GroupRange> groups;
    build_groups(keyed, groups);
    std::vector<uint32_t> packed(n);
    for (size_t i = 0; i < n; ++i) {
        packed[i] = keyed[i].index;
    }
    std::vector<KeyedIndex<Coord>>().swap(keyed);
    std::ranges::sort(groups, {}, &GroupRange::first_index);
    return { std::move(packed), std::move(groups) };
}

template<std::signed_integral Coord>
void subdivide_block(
    const splat::Splat& data, std::span<const uint32_t> block_indices, const Eigen::Vector3f& origin,
    const Eigen::Vector3f& scale, size_t size, SummaryReader& summary_reader, std::vector<GroupSummary>& merged
) {
    std::vector<KeyedIndex<Coord>> sub_keyed(block_indices.size());
    size_t cached_hot_page = std::numeric_limits<size_t>::max();
    splat::SplatChunkReadView hot;
    for (size_t i = 0; i < block_indices.size(); ++i) {
        const uint32_t index = block_indices[i];
        const size_t page = static_cast<size_t>(index) >> splat::Splat::PAGE_SHIFT;
        const size_t local = static_cast<size_t>(index) & splat::Splat::PAGE_MASK;
        if (page != cached_hot_page) {
            hot = data.pin_read_chunk(page, splat::ColHot, storage::PinHint::Streaming);
            cached_hot_page = page;
        }
        sub_keyed[i] = {
            { static_cast<Coord>((hot.x()[local] - origin.x()) * scale.x()),
                static_cast<Coord>((hot.y()[local] - origin.y()) * scale.y()),
                static_cast<Coord>((hot.z()[local] - origin.z()) * scale.z()) },
            index
        };
    }
    hot = {};
    std::vector<GroupRange> subgroups;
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
            summarize_keyed(summary_reader, std::span<const KeyedIndex<Coord>>(sub_keyed).subspan(subgroup.begin, subgroup.count))
        );
    }
}

splat::Splat skeleton(const splat::Splat& data, const Json& config) {
    const size_t target = target_count(data, config, 0.1f, 85000);
    if (!target || !data.size()) {
        return splat::Splat(0, 0);
    }
    const auto all_bounds = splat::bounds(data);
    const Eigen::Vector3f origin = all_bounds.min();
    const Eigen::Vector3f coarse_scale(50, 50, 50);
    auto [packed, groups] = fits_int32_keys(all_bounds, origin, coarse_scale)
                                ? build_coarse_groups<int32_t>(data, origin, coarse_scale)
                                : build_coarse_groups<int64_t>(data, origin, coarse_scale);
    auto packed_reservation =
        storage::TieredCache::current()->budget().reserve_compute(static_cast<uint64_t>(packed.size()) * sizeof(uint32_t));

    double ratio = 0.0;
    for (const auto& block : groups) {
        ratio += std::pow(static_cast<double>(block.count), 1.3);
    }
    ratio /= static_cast<double>(target) * 0.1;

    std::vector<GroupSummary> merged;
    merged.reserve(groups.size());
    SummaryReader summary_reader { &data };
    for (const auto& block : groups) {
        const auto block_indices = std::span<const uint32_t>(packed).subspan(block.begin, block.count);
        const size_t size = std::max<size_t>(
            1, static_cast<size_t>(std::ceil(std::pow(static_cast<double>(block.count), 1.3) / ratio))
        );
        if (size == 1) {
            merged.push_back(summarize_indices(summary_reader, block_indices));
            continue;
        }
        const auto box = splat::bounds(data, block_indices);
        const float count = std::ceil(std::cbrt(static_cast<float>(size)));
        const Eigen::Vector3f scale = count / box.sizes().array().max(1e-9f);
        if (fits_int32_keys(box, box.min(), scale)) {
            subdivide_block<int32_t>(data, block_indices, box.min(), scale, size, summary_reader, merged);
        } else {
            subdivide_block<int64_t>(data, block_indices, box.min(), scale, size, summary_reader, merged);
        }
    }
    summary_reader.chunk = {};
    if (merged.size() > target) {
        std::ranges::stable_sort(merged, std::ranges::greater {}, &GroupSummary::count);
        merged.resize(target);
    }
    splat::Splat output(merged.size(), 0);
    for (size_t page = 0; page < output.page_count(); ++page) {
        auto view = output.pin_write_chunk(page, splat::ColBase, true, storage::PinHint::Streaming);
        auto x = view.x(), y = view.y(), z = view.z(), alpha = view.alpha();
        auto sx = view.scale_x(), sy = view.scale_y(), sz = view.scale_z();
        auto qx = view.quat_x(), qy = view.quat_y(), qz = view.quat_z(), qw = view.quat_w();
        auto r = view.red(), g = view.green(), b = view.blue();
        const size_t base = view.start_row();
        for (size_t i = 0; i < view.count(); ++i) {
            const auto& group = merged[base + i];
            const double inv = 1.0 / static_cast<double>(group.count);
            // Preserve the existing loading-LOD data layout, including its zero Y scale.
            sx[i] = 0.005f;
            sy[i] = 0.0f;
            sz[i] = 0.005f;
            qx[i] = 0.0f;
            qy[i] = 0.0f;
            qz[i] = 0.0f;
            qw[i] = 1.0f;
            x[i] = static_cast<float>(group.sums[0] * inv);
            y[i] = static_cast<float>(group.sums[1] * inv);
            z[i] = static_cast<float>(group.sums[2] * inv);
            r[i] = static_cast<float>(group.sums[3] * inv);
            g[i] = static_cast<float>(group.sums[4] * inv);
            b[i] = static_cast<float>(group.sums[5] * inv);
            alpha[i] = static_cast<float>(group.sums[6] * inv);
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
