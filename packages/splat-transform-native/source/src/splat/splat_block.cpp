#include <splat/splat_block.h>
#include <utility/parallel.h>
#include <utility/thread_pool.h>
#include <Eigen/Dense>
#include <storage/memory_budget.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace splat_transform::splat {
namespace {
constexpr uint32_t LEAF_BIT = 1u << 31;

// Eigen's CornerType is dim bit encoded.
// bit_n indicates max(1) or min(0) on dim_n.
constexpr std::array<Eigen::AlignedBox3f::CornerType, 8> BOX_CORNERS = {
    Eigen::AlignedBox3f::CornerType::BottomLeftFloor, Eigen::AlignedBox3f::CornerType::BottomRightFloor,
    Eigen::AlignedBox3f::CornerType::TopLeftFloor, Eigen::AlignedBox3f::CornerType::TopRightFloor,
    Eigen::AlignedBox3f::CornerType::BottomLeftCeil, Eigen::AlignedBox3f::CornerType::BottomRightCeil,
    Eigen::AlignedBox3f::CornerType::TopLeftCeil, Eigen::AlignedBox3f::CornerType::TopRightCeil
};

void split_box(const Eigen::AlignedBox3f& box, splat::block::SplitNormal normal, Eigen::AlignedBox3f* out) {
    Eigen::Vector3f center = box.center();
    auto create_box = [&center, &box](Eigen::AlignedBox3f::CornerType corner_type) -> Eigen::AlignedBox3f {
        return Eigen::AlignedBox3f().extend(center).extend(box.corner(corner_type));
    };

    if (normal == splat::block::SplitNormal::None) {
        for (size_t c = 0; c < 8; ++c) {
            out[c] = create_box(BOX_CORNERS[c]);
        }
        return;
    }

    const auto dim = static_cast<size_t>(normal) - 1;
    const auto flag = 1 << dim;
    center[dim] = box.min()[dim]; // always min in normal dim.
    size_t count = 0;
    for (const auto corner_type : BOX_CORNERS) {
        if ((corner_type & flag) != 0) {
            out[count++] = create_box(corner_type);
        }
    }
}

size_t center_octant(
    const Eigen::Vector3f& mean, const Eigen::Vector3f& parent_center, splat::block::SplitNormal normal
) noexcept {
    switch (normal) {
    case splat::block::SplitNormal::None:
        return (mean.x() >= parent_center.x() ? size_t { 1 } : size_t { 0 }) |
               (mean.y() >= parent_center.y() ? size_t { 2 } : size_t { 0 }) |
               (mean.z() >= parent_center.z() ? size_t { 4 } : size_t { 0 });
    case splat::block::SplitNormal::X:
        return (mean.y() >= parent_center.y() ? size_t { 1 } : size_t { 0 }) |
               (mean.z() >= parent_center.z() ? size_t { 2 } : size_t { 0 });
    case splat::block::SplitNormal::Y:
        return (mean.x() >= parent_center.x() ? size_t { 1 } : size_t { 0 }) |
               (mean.z() >= parent_center.z() ? size_t { 2 } : size_t { 0 });
    case splat::block::SplitNormal::Z:
        return (mean.x() >= parent_center.x() ? size_t { 1 } : size_t { 0 }) |
               (mean.y() >= parent_center.y() ? size_t { 2 } : size_t { 0 });
    }
    return 0;
}

struct ChildMeta {
    Eigen::AlignedBox3f box;
    size_t count = 0;
    bool need_split = false;

    void compute_need_split(const Eigen::AlignedBox3f& parent_box, size_t max_block_size) {
        this->need_split = this->count > max_block_size &&
                           ((this->box.min() - parent_box.min()).norm() > 0.001f ||
                               (this->box.max() - parent_box.max()).norm() > 0.001f);
    }
};

struct MergePairs {
    std::array<std::pair<uint8_t, uint8_t>, 4> pairs {};
    size_t count = 0;
};

MergePairs find_mergeable_pairs(
    const std::array<ChildMeta, 8>& children, size_t fanout, size_t max_block_size
) noexcept {
    MergePairs current;
    MergePairs best;

    auto search = [&](auto&& self, size_t index, uint8_t unavailable) -> void {
        while (index < fanout && ((unavailable >> index) & 1u) != 0) {
            ++index;
        }
        if (index == fanout) {
            if (current.count > best.count) {
                best = current;
            }
            return;
        }

        const uint8_t next_unavail = static_cast<uint8_t>(unavailable | (1u << index));
        if (!children[index].need_split && children[index].count > 0) {
            // Split boxes follow hypercube corner order. Toggling one index bit selects a face neighbor.
            for (size_t neighbor_mask = 1; neighbor_mask < fanout; neighbor_mask <<= 1) {
                const size_t neighbor = index ^ neighbor_mask;
                if (((next_unavail >> neighbor) & 1u) == 0 && !children[neighbor].need_split &&
                    children[neighbor].count > 0 &&
                    children[index].count + children[neighbor].count <= max_block_size) {
                    current.pairs[current.count++] = {
                        static_cast<uint8_t>(index), static_cast<uint8_t>(neighbor)
                    };
                    self(self, index + 1, static_cast<uint8_t>(next_unavail | (1u << neighbor)));
                    --current.count;
                }
            }
        }
        self(self, index + 1, next_unavail);
    };

    search(search, 0, 0);
    return best;
}
} // namespace
} // namespace splat_transform::splat

namespace splat_transform::splat::block {
std::vector<Splat> split(Splat&& input, float precision, SplitNormal normal, bool compute_leaf_bounds) {
    if (!(precision > 0.0f)) {
        throw std::runtime_error("Invalid block split precision");
    }
    const size_t n = input.size();
    std::vector<Splat> results;
    if (n == 0 || precision >= 1.0f) {
        results.emplace_back(std::move(input));
        return results;
    }
    const auto max_block_size = std::max<size_t>(
        size_t { 1 }, static_cast<size_t>(static_cast<double>(n) * static_cast<double>(precision))
    );
    if (n <= max_block_size) {
        results.emplace_back(std::move(input));
        return results;
    }

    const auto cache = input.table().cache() ? input.table().cache() : storage::TieredCache::current();
    const size_t pages = input.page_count();
    const size_t fanout = (normal == SplitNormal::None) ? 8 : 4;

    auto outside_split_planes = [normal](
                                    const Eigen::Vector3f& mean,
                                    const Eigen::Vector3f& p_center,
                                    float r_bound
                                ) noexcept -> bool {
        switch (normal) {
        case SplitNormal::None:
            return std::abs(mean.x() - p_center.x()) > r_bound &&
                   std::abs(mean.y() - p_center.y()) > r_bound &&
                   std::abs(mean.z() - p_center.z()) > r_bound;
        case SplitNormal::X:
            return std::abs(mean.y() - p_center.y()) > r_bound &&
                   std::abs(mean.z() - p_center.z()) > r_bound;
        case SplitNormal::Y:
            return std::abs(mean.x() - p_center.x()) > r_bound &&
                   std::abs(mean.z() - p_center.z()) > r_bound;
        case SplitNormal::Z:
            return std::abs(mean.x() - p_center.x()) > r_bound &&
                   std::abs(mean.y() - p_center.y()) > r_bound;
        }
        return false;
    };

    // Phase 1: Level-synchronous BFS partitioning using a single compact uint32_t[N] assignment
    // array, streaming ONLY ColGeometry (Hot + Shape) 1 page at a time. ColColor and ColdSH stay
    // 100% untouched on disk!
    storage::ScopedReservation node_res;
    const uint64_t node_bytes = static_cast<uint64_t>(n) * sizeof(uint32_t);
    if (cache && node_bytes >= (uint64_t { 1 } << 20)) {
        node_res = cache->budget().reserve_compute(node_bytes);
    }
    auto row_node = std::make_unique_for_overwrite<uint32_t[]>(n);
    utility::threading::parallel_chunks(n, Splat::PAGE_ROWS, [&](size_t begin, size_t end) {
        std::fill_n(row_node.get() + begin, end - begin, 0u);
    });
    std::vector<Eigen::AlignedBox3f> active_boxes { input.bounding_box };
    std::vector<size_t> leaf_counts;

    while (!active_boxes.empty()) {
        const size_t active_count = active_boxes.size();
        const size_t total_slots = active_count * fanout;
        if (total_slots >= LEAF_BIT) {
            throw std::runtime_error("Block split exceeded maximum tree slot count");
        }

        std::vector<Eigen::AlignedBox3f> child_boxes(total_slots);
        std::vector<Eigen::Vector3f> active_centers(active_count);
        std::vector<uint8_t> active_box_finite(active_count, 0);
        for (size_t u = 0; u < active_count; ++u) {
            split_box(active_boxes[u], normal, child_boxes.data() + u * fanout);
            const Eigen::Vector3f c = active_boxes[u].center();
            active_centers[u] = c;
            active_box_finite[u] = (active_boxes[u].min().allFinite() && active_boxes[u].max().allFinite() &&
                                       c.allFinite() &&
                                       (active_boxes[u].min().array() <= active_boxes[u].max().array()).all())
                                       ? uint8_t { 1 }
                                       : uint8_t { 0 };
        }
        std::vector<size_t> child_counts(total_slots, 0);

        auto process_page = [&](size_t page, std::vector<size_t>& counts_out) {
            const size_t start = input.page_row_offset(page);
            const size_t count = input.page_row_count(page);
            uint32_t* page_nodes = row_node.get() + start;

            bool has_active_row = false;
            for (size_t i = 0; i < count; ++i) {
                if ((page_nodes[i] & LEAF_BIT) == 0) {
                    has_active_row = true;
                    break;
                }
            }
            if (!has_active_row) {
                return;
            }

            const auto chunk = input.pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
            const auto xs = chunk.x();
            const auto ys = chunk.y();
            const auto zs = chunk.z();
            const auto sxs = chunk.scale_x();
            const auto sys = chunk.scale_y();
            const auto szs = chunk.scale_z();
            const auto qxs = chunk.quat_x();
            const auto qys = chunk.quat_y();
            const auto qzs = chunk.quat_z();
            const auto qws = chunk.quat_w();

            for (size_t i = 0; i < count; ++i) {
                const uint32_t tag = page_nodes[i];
                if ((tag & LEAF_BIT) != 0) {
                    continue;
                }
                const size_t base = static_cast<size_t>(tag) * fanout;
                const Eigen::Vector3f mean(xs[i], ys[i], zs[i]);
                const Eigen::Vector3f& p_center = active_centers[tag];
                const float ax = std::abs(sxs[i]);
                const float ay = std::abs(sys[i]);
                const float az = std::abs(szs[i]);
                const float qx = qxs[i];
                const float qy = qys[i];
                const float qz = qzs[i];
                const float qw = qws[i];
                const float q_norm2 = qx * qx + qy * qy + qz * qz + qw * qw;

                bool assigned_fast = false;
                size_t best_child = 0;
                if (active_box_finite[tag] != 0 && mean.allFinite() && ax <= 1e18f && ay <= 1e18f && az <= 1e18f &&
                    q_norm2 >= 0.999f && q_norm2 <= 1.001f) {
                    const float max_s = std::max({ ax, ay, az });
                    const float r_bound = 3.03f * max_s;
                    if (outside_split_planes(mean, p_center, r_bound)) {
                        best_child = center_octant(mean, p_center, normal);
                        assigned_fast = true;
                    }
                }
                if (!assigned_fast) {
                    Eigen::Quaternionf rot;
                    rot.coeffs() = Eigen::Vector4f(qx, qy, qz, qw);
                    const auto box = Gaussian::bounding_box(mean, Eigen::Vector3f(sxs[i], sys[i], szs[i]), rot);
                    float max_interaction = -1.0f;
                    for (size_t c = 0; c < fanout; ++c) {
                        const auto intersection = child_boxes[base + c].intersection(box);
                        if (!intersection.isEmpty()) {
                            const float current = intersection.volume();
                            if (current > max_interaction) {
                                max_interaction = current;
                                best_child = c;
                            }
                        }
                    }
                    if (max_interaction <= 0.0f) {
                        best_child = center_octant(mean, p_center, normal);
                    }
                }
                const uint32_t slot = static_cast<uint32_t>(base + best_child);
                page_nodes[i] = slot;
                ++counts_out[slot];
            }
        };

        auto& pool = utility::threading::default_pool();
        const uint32_t max_workers = static_cast<uint32_t>(std::min<size_t>(pool.thread_count(), pages));
        uint32_t workers = max_workers;
        if (workers > 1 && cache) {
            const auto& parts = input.table().layout().partitions;
            const uint64_t geom_page_bytes =
                (parts.size() > 0 ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) +
                (parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL);
            const uint64_t per_worker_bytes =
                geom_page_bytes + static_cast<uint64_t>(total_slots) * sizeof(size_t);
            workers = cache->budget().recommended_concurrency(per_worker_bytes, max_workers);
        }

        if (workers <= 1) {
            for (size_t page = 0; page < pages; ++page) {
                process_page(page, child_counts);
            }
        } else {
            std::atomic<size_t> next_page { 0 };
            std::vector<std::vector<size_t>> worker_counts(workers);
            utility::threading::parallel_chunks(
                workers,
                1,
                [&](size_t wb, size_t we) {
                    for (size_t w = wb; w < we; ++w) {
                        auto& local_counts = worker_counts[w];
                        local_counts.assign(total_slots, 0);
                        for (size_t page = next_page.fetch_add(1, std::memory_order_relaxed); page < pages;
                            page = next_page.fetch_add(1, std::memory_order_relaxed)) {
                            process_page(page, local_counts);
                        }
                    }
                },
                workers
            );
            for (const auto& local_counts : worker_counts) {
                for (size_t s = 0; s < total_slots; ++s) {
                    child_counts[s] += local_counts[s];
                }
            }
        }

        std::vector<uint32_t> remap(total_slots, 0u);
        std::vector<Eigen::AlignedBox3f> next_active_boxes;

        for (size_t u = 0; u < active_count; ++u) {
            const size_t base = u * fanout;
            std::array<ChildMeta, 8> children;
            std::array<uint8_t, 8> merged_into;
            for (size_t c = 0; c < fanout; ++c) {
                children[c].box = child_boxes[base + c];
                children[c].count = child_counts[base + c];
                children[c].compute_need_split(active_boxes[u], max_block_size);
                merged_into[c] = static_cast<uint8_t>(c);
            }

            const auto merge_pairs = find_mergeable_pairs(children, fanout, max_block_size);
            for (size_t p = 0; p < merge_pairs.count; ++p) {
                const auto [i, neighbor] = merge_pairs.pairs[p];
                children[i].count += children[neighbor].count;
                children[i].box.extend(children[neighbor].box);
                children[neighbor].box.setEmpty();
                children[neighbor].count = 0;
                merged_into[neighbor] = i;
            }

            std::array<uint32_t, 8> canonical_target {};
            for (size_t c = 0; c < fanout; ++c) {
                if (children[c].count == 0) {
                    continue;
                }
                if (children[c].need_split) {
                    if (next_active_boxes.size() >= LEAF_BIT) {
                        throw std::runtime_error("Block split exceeded maximum active node count");
                    }
                    canonical_target[c] = static_cast<uint32_t>(next_active_boxes.size());
                    next_active_boxes.push_back(children[c].box);
                } else {
                    if (leaf_counts.size() >= LEAF_BIT) {
                        throw std::runtime_error("Block split exceeded maximum leaf count");
                    }
                    canonical_target[c] = LEAF_BIT | static_cast<uint32_t>(leaf_counts.size());
                    leaf_counts.push_back(children[c].count);
                }
            }
            for (size_t c = 0; c < fanout; ++c) {
                remap[base + c] = canonical_target[merged_into[c]];
            }
        }

        utility::threading::parallel_chunks(n, Splat::PAGE_ROWS, [&](size_t begin, size_t end) {
            uint32_t* nodes = row_node.get();
            for (size_t r = begin; r < end; ++r) {
                const uint32_t tag = nodes[r];
                if ((tag & LEAF_BIT) == 0) {
                    nodes[r] = remap[tag];
                }
            }
        });

        active_boxes = std::move(next_active_boxes);
    }

    const size_t num_leaves = leaf_counts.size();
    if (num_leaves == 0) {
        input.clear();
        return results;
    }
    // Clear LEAF_BIT so row_node[r] is directly leaf_id in [0, num_leaves).
    utility::threading::parallel_chunks(n, Splat::PAGE_ROWS, [&](size_t begin, size_t end) {
        uint32_t* nodes = row_node.get();
        for (size_t r = begin; r < end; ++r) {
            nodes[r] &= ~LEAF_BIT;
        }
    });

    // Phase 2: Pre-allocate lazy leaf Splats (0 RAM until written) marked Archive tier so finished
    // leaf pages spill cleanly to L2 disk, and scatter rows partition-by-partition in reverse
    // partition order (ColdSH -> ColColor -> ColShape -> ColHot), dropping source partitions early.
    results.reserve(num_leaves);
    for (size_t l = 0; l < num_leaves; ++l) {
        Splat leaf(leaf_counts[l], input.sh_degree, cache);
        leaf.demote_to_archive();
        results.push_back(std::move(leaf));
    }

    static_assert(Splat::PAGE_ROWS <= 65536, "local_rows assumes page row index fits in uint16_t");
    struct DstPageTask {
        uint32_t leaf_b;
        uint32_t prefix_slot;
        size_t dst_page;
        size_t row_begin;
        size_t row_end;
    };

    auto& pool = utility::threading::default_pool();
    const size_t pool_threads = pool.thread_count();
    const size_t part_count = input.table().partition_count();
    std::vector<size_t> leaf_cursors(num_leaves, 0);
    std::vector<size_t> batch_win_totals;
    std::vector<size_t> leaf_win_start;
    std::vector<DstPageTask> dst_tasks;
    std::vector<uint32_t> multi_leaf_b;
    std::vector<size_t> w_prefix;

    for (size_t part = part_count; part-- > 0;) {
        const auto& plan = input.table().layout().partitions[part];
        const size_t page_bytes = std::max<size_t>(1, plan.page_byte_size);
        const size_t stride = plan.row_stride_bytes / sizeof(float);
        const size_t field_count = plan.fields.size();
        const bool is_unlimited = !cache || cache->budget().is_unlimited();
        const uint64_t limit = is_unlimited ? 0 : cache->budget().limit_bytes();
        const uint64_t reserved = is_unlimited ? 0 : cache->budget().reserved_bytes();
        const uint64_t total_usable = (!is_unlimited && limit > reserved) ? (limit - reserved) : 0;
        const size_t batch_leaves = is_unlimited
                                        ? num_leaves
                                        : std::clamp<size_t>(
                                              static_cast<size_t>((total_usable / 2) / page_bytes),
                                              size_t { 1 },
                                              num_leaves
                                          );

        std::fill(leaf_cursors.begin(), leaf_cursors.end(), size_t { 0 });

        for (size_t leaf_begin = 0; leaf_begin < num_leaves; leaf_begin += batch_leaves) {
            const size_t leaf_end = std::min(num_leaves, leaf_begin + batch_leaves);
            const size_t batch_count = leaf_end - leaf_begin;
            const size_t stride_off = batch_count + 1;
            const bool full_batch = (batch_count == num_leaves);

            const uint64_t off_per_page = static_cast<uint64_t>(stride_off) * sizeof(uint32_t);
            const uint64_t scratch_per_page =
                static_cast<uint64_t>(Splat::PAGE_ROWS) * sizeof(uint16_t) + off_per_page;
            size_t win_pages = pages;
            if (is_unlimited) {
                const size_t max_by_off = static_cast<size_t>(
                    std::max<uint64_t>(1, (uint64_t { 256 } << 20) / std::max<uint64_t>(off_per_page, 1))
                );
                win_pages = std::clamp<size_t>(pages, size_t { 1 }, max_by_off);
            } else {
                const uint64_t dst_active_bytes = static_cast<uint64_t>(batch_count) * page_bytes;
                const uint64_t cur_reserved = cache->budget().reserved_bytes();
                const uint64_t after_res = limit > cur_reserved ? (limit - cur_reserved) : 0;
                const uint64_t remaining = after_res > dst_active_bytes ? (after_res - dst_active_bytes) : 0;
                const uint64_t win_budget = (remaining / 4) * 3;
                const uint64_t bytes_per_win_page = static_cast<uint64_t>(page_bytes) + scratch_per_page;
                win_pages = std::clamp<size_t>(
                    static_cast<size_t>(win_budget / std::max<uint64_t>(bytes_per_win_page, 1)),
                    size_t { 1 },
                    pages
                );
                if (full_batch) {
                    const uint64_t target_stream_bytes = std::min<uint64_t>(uint64_t { 768 } << 20, remaining / 3);
                    const size_t stream_cap = std::max<size_t>(
                        pool_threads * 2,
                        static_cast<size_t>(target_stream_bytes / std::max<uint64_t>(bytes_per_win_page, 1))
                    );
                    win_pages = std::min(win_pages, std::max<size_t>(1, stream_cap));
                }
            }

            batch_win_totals.resize(batch_count);
            leaf_win_start.resize(batch_count);

            for (size_t p_begin = 0; p_begin < pages; p_begin += win_pages) {
                const size_t p_end = std::min(pages, p_begin + win_pages);
                const size_t W = p_end - p_begin;

                storage::ScopedReservation win_res;
                const uint64_t est_win_scratch = static_cast<uint64_t>(W) * scratch_per_page;
                if (!is_unlimited && est_win_scratch >= (uint64_t { 1 } << 20)) {
                    win_res = cache->budget().reserve_compute(est_win_scratch);
                }

                auto win_offsets = std::make_unique_for_overwrite<uint32_t[]>(W * stride_off);
                std::vector<std::vector<uint16_t>> win_local_rows(W);
                std::vector<storage::PartitionReadLease> src_leases(W);

                // Step 1: In parallel across source pages w in [0, W), build per-leaf local row
                // indices and pin matching source pages.
                auto build_source_page = [&](size_t w, std::vector<uint32_t>& cursors) {
                    const size_t page = p_begin + w;
                    const size_t start = input.page_row_offset(page);
                    const size_t rows = input.page_row_count(page);
                    const uint32_t* nodes = row_node.get() + start;
                    uint32_t* off_w = win_offsets.get() + w * stride_off;
                    std::fill_n(off_w, stride_off, 0u);

                    uint32_t matched = 0;
                    if (full_batch) {
                        for (size_t i = 0; i < rows; ++i) {
                            ++off_w[1 + nodes[i]];
                        }
                        matched = static_cast<uint32_t>(rows);
                    } else {
                        for (size_t i = 0; i < rows; ++i) {
                            const uint32_t leaf_id = nodes[i];
                            if (leaf_id >= leaf_begin && leaf_id < leaf_end) {
                                ++off_w[1 + (leaf_id - leaf_begin)];
                                ++matched;
                            }
                        }
                    }
                    if (matched == 0) {
                        return;
                    }

                    uint32_t running = 0;
                    for (size_t b = 0; b < batch_count; ++b) {
                        const uint32_t cnt = off_w[b + 1];
                        off_w[b] = running;
                        running += cnt;
                    }
                    off_w[batch_count] = running;

                    auto& local = win_local_rows[w];
                    local.resize(matched);
                    std::copy_n(off_w, batch_count, cursors.data());
                    if (full_batch) {
                        for (size_t i = 0; i < rows; ++i) {
                            local[cursors[nodes[i]]++] = static_cast<uint16_t>(i);
                        }
                    } else {
                        for (size_t i = 0; i < rows; ++i) {
                            const uint32_t leaf_id = nodes[i];
                            if (leaf_id >= leaf_begin && leaf_id < leaf_end) {
                                local[cursors[leaf_id - leaf_begin]++] = static_cast<uint16_t>(i);
                            }
                        }
                    }

                    src_leases[w] = input.table().pin_read_partition(part, page, storage::PinHint::Streaming);
                };

                const size_t step1_workers = std::min(pool_threads, W);
                std::atomic<size_t> next_w { 0 };
                utility::threading::parallel_chunks(
                    step1_workers,
                    1,
                    [&](size_t, size_t) {
                        std::vector<uint32_t> cursors(batch_count);
                        for (size_t w = next_w.fetch_add(1, std::memory_order_relaxed); w < W;
                            w = next_w.fetch_add(1, std::memory_order_relaxed)) {
                            build_source_page(w, cursors);
                        }
                    },
                    step1_workers
                );

                // Step 2: Deterministic per-leaf window totals, cursor advancement, and disjoint
                // (leaf, dst_page) task decomposition (works identically on random and clustered inputs).
                std::fill(batch_win_totals.begin(), batch_win_totals.end(), size_t { 0 });
                uint64_t actual_pinned_src_pages = 0;
                for (size_t w = 0; w < W; ++w) {
                    if (src_leases[w]) {
                        ++actual_pinned_src_pages;
                    }
                    const uint32_t* off_w = win_offsets.get() + w * stride_off;
                    if (off_w[batch_count] == 0) {
                        continue;
                    }
                    for (size_t b = 0; b < batch_count; ++b) {
                        batch_win_totals[b] += static_cast<size_t>(off_w[b + 1] - off_w[b]);
                    }
                }

                dst_tasks.clear();
                multi_leaf_b.clear();
                for (size_t b = 0; b < batch_count; ++b) {
                    const size_t total = batch_win_totals[b];
                    leaf_win_start[b] = leaf_cursors[leaf_begin + b];
                    if (total == 0) {
                        continue;
                    }
                    const size_t leaf_start = leaf_win_start[b];
                    const size_t leaf_end_row = leaf_start + total;
                    leaf_cursors[leaf_begin + b] = leaf_end_row;

                    const size_t first_dp = leaf_start >> Splat::PAGE_SHIFT;
                    const size_t last_dp = (leaf_end_row - 1) >> Splat::PAGE_SHIFT;
                    if (first_dp == last_dp) {
                        dst_tasks.push_back(DstPageTask { .leaf_b = static_cast<uint32_t>(b), .prefix_slot = std::numeric_limits<uint32_t>::max(), .dst_page = first_dp, .row_begin = leaf_start, .row_end = leaf_end_row });
                    } else {
                        const auto slot = static_cast<uint32_t>(multi_leaf_b.size());
                        multi_leaf_b.push_back(static_cast<uint32_t>(b));
                        for (size_t dp = first_dp; dp <= last_dp; ++dp) {
                            dst_tasks.push_back(DstPageTask { .leaf_b = static_cast<uint32_t>(b), .prefix_slot = slot, .dst_page = dp, .row_begin = std::max(leaf_start, dp * Splat::PAGE_ROWS), .row_end = std::min(leaf_end_row, (dp + 1) * Splat::PAGE_ROWS) });
                        }
                    }
                }

                if (dst_tasks.empty()) {
                    src_leases.clear();
                    if (full_batch) {
                        input.table().reset_partition_pages(part, p_begin, p_end);
                    }
                    continue;
                }

                const size_t multi_count = multi_leaf_b.size();
                if (multi_count > 0) {
                    w_prefix.resize(multi_count * (W + 1));
                    for (size_t m = 0; m < multi_count; ++m) {
                        w_prefix[m * (W + 1)] = leaf_win_start[multi_leaf_b[m]];
                    }
                    for (size_t w = 0; w < W; ++w) {
                        const uint32_t* off_w = win_offsets.get() + w * stride_off;
                        for (size_t m = 0; m < multi_count; ++m) {
                            const uint32_t b = multi_leaf_b[m];
                            size_t* pref = w_prefix.data() + m * (W + 1);
                            pref[w + 1] = pref[w] + static_cast<size_t>(off_w[b + 1] - off_w[b]);
                        }
                    }
                }

                // Step 3: Scatter in parallel across disjoint (leaf, dst_page) tasks; each task pins
                // its unique destination PageControlBlock once and copies rows across ascending source
                // pages w for 100% deterministic row ordering and full multi-core saturation.
                const size_t max_scatter = std::min(pool_threads, dst_tasks.size());
                size_t scatter_workers = max_scatter;
                if (scatter_workers > 1 && !is_unlimited) {
                    const uint64_t pinned_src = actual_pinned_src_pages * static_cast<uint64_t>(page_bytes);
                    const uint64_t cur_reserved = cache->budget().reserved_bytes();
                    const uint64_t after_res = limit > cur_reserved ? (limit - cur_reserved) : 0;
                    const uint64_t headroom = after_res > pinned_src ? (after_res - pinned_src) : 0;
                    const uint64_t by_headroom = headroom / std::max<uint64_t>(page_bytes, 1);
                    const uint64_t bound = std::min(
                        by_headroom,
                        static_cast<uint64_t>(cache->budget().recommended_concurrency(
                            page_bytes, static_cast<uint32_t>(max_scatter)
                        ))
                    );
                    scatter_workers = static_cast<size_t>(std::clamp<uint64_t>(
                        bound, uint64_t { 1 }, static_cast<uint64_t>(max_scatter)
                    ));
                }

                auto run_dst_page_task = [&](const DstPageTask& task) {
                    const size_t b = task.leaf_b;
                    const size_t leaf_idx = leaf_begin + b;
                    auto& leaf_table = results[leaf_idx].table();
                    const size_t dst_page = task.dst_page;
                    const size_t dst_page_rows = leaf_table.page_valid_rows(dst_page);
                    size_t dst_local = task.row_begin & Splat::PAGE_MASK;
                    size_t need = task.row_end - task.row_begin;

                    const bool overwrite_full = (dst_local == 0) && (need == dst_page_rows);
                    const bool page_completed = (dst_local + need == dst_page_rows);
                    const auto dst_hint = page_completed ? storage::PinHint::Streaming : storage::PinHint::Normal;
                    auto dst_lease = leaf_table.pin_write_partition(part, dst_page, overwrite_full, dst_hint);

                    size_t w = 0;
                    size_t skip = 0;
                    if (task.prefix_slot != std::numeric_limits<uint32_t>::max()) {
                        const size_t* pref = w_prefix.data() + static_cast<size_t>(task.prefix_slot) * (W + 1);
                        const size_t* it = std::upper_bound(pref, pref + W + 1, task.row_begin);
                        w = static_cast<size_t>(it - pref) - 1;
                        skip = task.row_begin - pref[w];
                    }

                    for (; w < W && need > 0; ++w) {
                        const uint32_t* off_w = win_offsets.get() + w * stride_off;
                        const size_t off_begin = static_cast<size_t>(off_w[b]) + skip;
                        const size_t off_end = static_cast<size_t>(off_w[b + 1]);
                        skip = 0;
                        if (off_begin >= off_end) {
                            continue;
                        }
                        const size_t take = std::min(need, off_end - off_begin);
                        const auto& src_lease = src_leases[w];
                        const uint16_t* idx_ptr = win_local_rows[w].data() + off_begin;
                        if (plan.layout == storage::AccessPattern::ColumnarSoA) {
                            for (size_t f = 0; f < field_count; ++f) {
                                const float* src_col = src_lease.column<float>(f).data();
                                float* dst_col = dst_lease.column<float>(f).data() + dst_local;
                                for (size_t k = 0; k < take; ++k) {
                                    dst_col[k] = src_col[idx_ptr[k]];
                                }
                            }
                        } else {
                            const float* src_ptr = src_lease.tuples<float>().data();
                            float* dst_ptr = dst_lease.tuples<float>().data() + dst_local * stride;
                            for (size_t k = 0; k < take; ++k) {
                                std::copy_n(
                                    src_ptr + static_cast<size_t>(idx_ptr[k]) * stride,
                                    stride,
                                    dst_ptr + k * stride
                                );
                            }
                        }
                        dst_local += take;
                        need -= take;
                    }
                };

                utility::threading::parallel_chunks(
                    dst_tasks.size(),
                    1,
                    [&](size_t begin, size_t end) {
                        for (size_t t = begin; t < end; ++t) {
                            run_dst_page_task(dst_tasks[t]);
                        }
                    },
                    scatter_workers
                );

                src_leases.clear();
                if (full_batch) {
                    input.table().reset_partition_pages(part, p_begin, p_end);
                }
            }
        }

        if (part > 0) {
            input.table().drop_tail_partitions(part);
        } else {
            input.clear();
        }
    }

    // Free assignment scratch before computing compact bounding boxes.
    row_node.reset();
    node_res.release();

    if (compute_leaf_bounds) {
        // Parallel compact bounding box computation across disjoint leaves, throttled for
        // 2 active pages of ColHot + ColShape + per-leaf area-sort `ref` scratch per worker.
        const size_t max_leaf_rows = *std::max_element(leaf_counts.begin(), leaf_counts.end());
        const uint32_t max_bbox_workers = static_cast<uint32_t>(std::min(pool_threads, num_leaves));
        uint32_t bbox_workers = max_bbox_workers;
        if (bbox_workers > 1 && cache) {
            const auto& res_parts = results[0].table().layout().partitions;
            const uint64_t geom_page_bytes =
                (res_parts.size() > 0 ? static_cast<uint64_t>(res_parts[0].page_byte_size) : 0ULL) +
                (res_parts.size() > 1 ? static_cast<uint64_t>(res_parts[1].page_byte_size) : 0ULL);
            const uint64_t per_worker_bytes = std::max<uint64_t>(
                1,
                2ULL * geom_page_bytes +
                    static_cast<uint64_t>(max_leaf_rows) * sizeof(std::pair<uint32_t, float>)
            );
            bbox_workers = cache->budget().recommended_concurrency(per_worker_bytes, max_bbox_workers);
        }

        utility::threading::parallel_chunks(
            num_leaves,
            1,
            [&](size_t begin, size_t end) {
                for (size_t idx = begin; idx < end; ++idx) {
                    // Use compacted bounding box to reduce outlier influence.
                    results[idx].compute_compact_bounding_box();
                    results[idx].demote_to_archive();
                }
            },
            bbox_workers
        );
    }

    return results;
}
} // namespace splat_transform::splat::block
