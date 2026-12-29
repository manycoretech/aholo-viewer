#include <splat/splat_lod.h>
#include <splat/splat.h>
#include <utility/logger.h>
#include <utility/parallel.h>
#include <utility/radix_sort.h>
#include <utility/thread_pool.h>
#include <Eigen/Dense>
#include <nanoflann.hpp>
#include <storage/memory_budget.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <numeric>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_X64) || defined(_M_IX86)
#include <xmmintrin.h>
#elif defined(_M_ARM64)
#include <intrin.h>
#endif
#endif

namespace splat_transform::splat {
namespace {
constexpr double TWO_PI_POW_1_5 = 0x1.f7fccep+3;
constexpr double EPS_COV = 1e-8;
constexpr double LOG_2PI = 1.8378771;
constexpr float OPACITY_PRUNE_THRESHOLD = 0.005f;
constexpr size_t AUTO_LOD_MIN_BLOCK_ROWS = 250000;
constexpr size_t AUTO_LOD_MAX_BLOCK_ROWS = 3000000;
constexpr size_t LOD_ROWS_PER_THREAD_TOKEN = 312500;
constexpr size_t LOD_MAX_BLOCK_THREAD_TOKENS = 10;
constexpr size_t MIN_REDUCE_SIZE = 2000;
constexpr size_t MAX_REDUCE_STEPS = 20;

struct SplatLod {
    std::vector<Splat> splats;
    std::vector<uint32_t> levels;
};

constexpr size_t estimate_lod_thread_tokens(size_t rows) noexcept {
    return std::clamp<size_t>(rows / LOD_ROWS_PER_THREAD_TOKEN, size_t { 1 }, LOD_MAX_BLOCK_THREAD_TOKENS);
}

inline void prefetch_read(const void* ptr) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(ptr, 0, 3);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_prefetch(static_cast<const char*>(ptr), _MM_HINT_T0);
#elif defined(_MSC_VER) && defined(_M_ARM64)
    __prefetch(ptr);
#else
    (void)ptr;
#endif
}

struct EdgePair {
    uint32_t u;
    uint32_t v;
};
static_assert(sizeof(EdgePair) == 8 && std::is_trivially_copyable_v<EdgePair> && std::is_trivially_default_constructible_v<EdgePair>);

struct SortEntry {
    uint64_t key;
    uint32_t u;
    uint32_t v;
};
static_assert(
    sizeof(SortEntry) == 16 && std::is_trivially_copyable_v<SortEntry> &&
    std::is_trivially_default_constructible_v<SortEntry>
);

// True simultaneous peak working-set bytes for a block currently holding `rows` active splats.
// KDTree, GaussianCache (184 B/splat), order32/stable_sort, and next WorkingCloud run in
// non-overlapping scoped phases.
constexpr uint64_t estimate_lod_bytes(size_t rows, size_t attr_count) noexcept {
    return static_cast<uint64_t>(rows) * (664ULL + static_cast<uint64_t>(attr_count) * 4ULL);
}

// Mean single-block Step-0 physical working set for user-facing budget warnings
// (WorkingCloud + 184 B GaussianCache + typical K/2 = 8 undirected edges + ~40 B heap overhead).
constexpr uint64_t estimate_lod_warning_bytes(size_t rows, size_t attr_count) noexcept {
    return static_cast<uint64_t>(rows) * (352ULL + static_cast<uint64_t>(attr_count) * 4ULL);
}

void warn_if_lod_block_exceeds_budget(
    const std::shared_ptr<storage::TieredCache>& cache,
    size_t block_rows,
    size_t attr_count,
    bool retain_base_level
) {
    if (!cache || cache->budget().is_unlimited()) {
        return;
    }
    const uint64_t block_bytes = estimate_lod_warning_bytes(block_rows, attr_count);
    const uint64_t limit = cache->budget().limit_bytes();
    if (block_bytes <= limit) {
        return;
    }
    utility::logger().warn(
        "Largest LOD block (", block_rows, " Gaussians, estimated working set ",
        utility::format_size(static_cast<size_t>(block_bytes)), ") exceeds memoryLimit (",
        utility::format_size(static_cast<size_t>(limit)),
        "); processing one block at a time may temporarily exceed memoryLimit.",
        retain_base_level ? " Increase memoryLimit or reduce maxChunkCounts." : " Increase memoryLimit."
    );
}

// Contiguous RAM-resident working set for a single block during iterative LOD reduction.
// Eliminates per-point heap allocations for SH coefficients while keeping exact float math.
struct WorkingCloud {
    uint32_t sh_degree = 0;
    size_t sh_size = 3; // 3 DC RGB + SH_COUNTS[sh_degree]
    std::vector<Eigen::Vector3f> mean;
    std::vector<Eigen::Vector3f> scale;
    std::vector<Eigen::Quaternionf> rotation;
    std::vector<float> opacity;
    std::vector<float> sh;

    explicit WorkingCloud(uint32_t degree = 0) : sh_degree(degree), sh_size(3 + SH_COUNTS[degree]) {}

    size_t size() const noexcept { return this->mean.size(); }

    void reserve(size_t capacity) {
        this->mean.reserve(capacity);
        this->scale.reserve(capacity);
        this->rotation.reserve(capacity);
        this->opacity.reserve(capacity);
        this->sh.reserve(capacity * this->sh_size);
    }

    void resize(size_t count) {
        this->mean.resize(count);
        this->scale.resize(count);
        this->rotation.resize(count);
        this->opacity.resize(count);
        this->sh.resize(count * this->sh_size);
    }

    static size_t compute_page_workers(
        const Splat& splat, const std::atomic<size_t>* active_blocks
    ) noexcept {
        const size_t pages = splat.page_count();
        if (pages <= 1) {
            return 1;
        }
        auto& pool = utility::threading::default_pool();
        const size_t pool_threads = pool.thread_count();
        if (pool_threads <= 1) {
            return 1;
        }
        const size_t active =
            active_blocks != nullptr ? std::max<size_t>(1, active_blocks->load(std::memory_order_relaxed)) : 1;
        const size_t target = (pool_threads + active - 1) / active;
        const size_t max_w = std::min(pages, std::max<size_t>(1, target));
        if (max_w <= 1) {
            return 1;
        }
        const auto cache = splat.table().cache() ? splat.table().cache() : storage::TieredCache::current();
        if (cache && !cache->budget().is_unlimited()) {
            uint64_t all_page_bytes = 0;
            for (const auto& p : splat.table().layout().partitions) {
                all_page_bytes += static_cast<uint64_t>(p.page_byte_size);
            }
            return cache->budget().recommended_concurrency(
                std::max<uint64_t>(1, all_page_bytes), static_cast<uint32_t>(max_w)
            );
        }
        return max_w;
    }

    static WorkingCloud from_pruned_splat(
        const Splat& input,
        const std::atomic<size_t>* active_blocks = nullptr,
        bool sanitize_scales = false
    ) {
        WorkingCloud out(input.sh_degree);
        const size_t sh_rest_count = SH_COUNTS[input.sh_degree];
        const size_t pages = input.page_count();
        if (pages == 0) {
            return out;
        }

        auto valid_scale = [](float v) noexcept { return std::isfinite(v) && v > 0.0f; };
        const size_t workers = compute_page_workers(input, active_blocks);

        // Two-pass prune: Pass 1 counts survivors scanning ONLY ColHot/ColGeometry;
        // Pass 2 scatters surviving rows into deterministic page offsets.
        std::vector<size_t> page_offsets(pages + 1, 0);
        utility::threading::parallel_chunks(
            pages,
            1,
            [&](size_t pb, size_t pe) {
                for (size_t page = pb; page < pe; ++page) {
                    const auto chunk = input.pin_read_chunk(
                        page, sanitize_scales ? ColHot : ColGeometry, storage::PinHint::Streaming
                    );
                    const size_t n = chunk.count();
                    const auto alphas = chunk.alpha();
                    size_t kept = 0;
                    if (sanitize_scales) {
                        for (size_t i = 0; i < n; ++i) {
                            const float alpha = alphas[i];
                            if (std::isfinite(alpha) && alpha >= OPACITY_PRUNE_THRESHOLD) {
                                ++kept;
                            }
                        }
                    } else {
                        const auto sxs = chunk.scale_x();
                        const auto sys = chunk.scale_y();
                        const auto szs = chunk.scale_z();
                        for (size_t i = 0; i < n; ++i) {
                            const float alpha = alphas[i];
                            if (valid_scale(sxs[i]) && valid_scale(sys[i]) && valid_scale(szs[i]) &&
                                std::isfinite(alpha) && alpha >= OPACITY_PRUNE_THRESHOLD) {
                                ++kept;
                            }
                        }
                    }
                    page_offsets[page + 1] = kept;
                }
            },
            workers
        );
        for (size_t p = 0; p < pages; ++p) {
            page_offsets[p + 1] += page_offsets[p];
        }
        const size_t total = page_offsets[pages];
        if (total == 0) {
            return out;
        }
        out.resize(total);

        utility::threading::parallel_chunks(
            pages,
            1,
            [&](size_t pb, size_t pe) {
                for (size_t page = pb; page < pe; ++page) {
                    size_t dst = page_offsets[page];
                    const size_t dst_end = page_offsets[page + 1];
                    if (dst == dst_end) {
                        continue;
                    }
                    const auto chunk = input.pin_read_chunk(page, ColAll, storage::PinHint::Streaming);
                    const size_t n = chunk.count();
                    const auto xs = chunk.x();
                    const auto ys = chunk.y();
                    const auto zs = chunk.z();
                    const auto alphas = chunk.alpha();
                    const auto sxs = chunk.scale_x();
                    const auto sys = chunk.scale_y();
                    const auto szs = chunk.scale_z();
                    const auto qxs = chunk.quat_x();
                    const auto qys = chunk.quat_y();
                    const auto qzs = chunk.quat_z();
                    const auto qws = chunk.quat_w();
                    const auto rs = chunk.red();
                    const auto gs = chunk.green();
                    const auto bs = chunk.blue();
                    const auto sh_rest = chunk.sh_rest();
                    for (size_t i = 0; i < n; ++i) {
                        const float alpha = alphas[i];
                        if (!std::isfinite(alpha) || alpha < OPACITY_PRUNE_THRESHOLD) {
                            continue;
                        }
                        float sx = sxs[i];
                        float sy = sys[i];
                        float sz = szs[i];
                        const bool ok_x = valid_scale(sx);
                        const bool ok_y = valid_scale(sy);
                        const bool ok_z = valid_scale(sz);
                        if (!ok_x || !ok_y || !ok_z) {
                            if (!sanitize_scales) {
                                continue;
                            }
                            if (!ok_x) {
                                sx = 1e-6f;
                            }
                            if (!ok_y) {
                                sy = 1e-6f;
                            }
                            if (!ok_z) {
                                sz = 1e-6f;
                            }
                        }
                        out.mean[dst] = Eigen::Vector3f(xs[i], ys[i], zs[i]);
                        out.scale[dst] = Eigen::Vector3f(sx, sy, sz);
                        Eigen::Quaternionf rot;
                        rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
                        out.rotation[dst] = rot;
                        out.opacity[dst] = alpha;
                        float* sh_dst = out.sh.data() + dst * out.sh_size;
                        sh_dst[0] = rs[i];
                        sh_dst[1] = gs[i];
                        sh_dst[2] = bs[i];
                        if (sh_rest_count > 0) {
                            std::copy_n(sh_rest.data() + i * sh_rest_count, sh_rest_count, sh_dst + 3);
                        }
                        ++dst;
                    }
                    assert(dst == dst_end);
                }
            },
            workers
        );
        return out;
    }

    Splat to_splat(
        std::shared_ptr<storage::TieredCache> cache, const std::atomic<size_t>* active_blocks = nullptr
    ) const {
        Splat out(this->size(), this->sh_degree, std::move(cache));
        const size_t sh_rest_count = SH_COUNTS[this->sh_degree];
        const size_t pages = out.page_count();
        if (pages == 0) {
            return out;
        }

        const size_t workers = compute_page_workers(out, active_blocks);
        utility::threading::parallel_chunks(
            pages,
            1,
            [&](size_t pb, size_t pe) {
                for (size_t page = pb; page < pe; ++page) {
                    const size_t start = out.page_row_offset(page);
                    const size_t count = out.page_row_count(page);
                    auto chunk = out.pin_write_chunk(page, ColAll, true, storage::PinHint::Streaming);
                    auto xs = chunk.x();
                    auto ys = chunk.y();
                    auto zs = chunk.z();
                    auto alphas = chunk.alpha();
                    auto sxs = chunk.scale_x();
                    auto sys = chunk.scale_y();
                    auto szs = chunk.scale_z();
                    auto qxs = chunk.quat_x();
                    auto qys = chunk.quat_y();
                    auto qzs = chunk.quat_z();
                    auto qws = chunk.quat_w();
                    auto rs = chunk.red();
                    auto gs = chunk.green();
                    auto bs = chunk.blue();
                    auto sh_rest = chunk.sh_rest();
                    for (size_t i = 0; i < count; ++i) {
                        const size_t row = start + i;
                        const auto& m = this->mean[row];
                        const auto& s = this->scale[row];
                        const auto q = this->rotation[row].coeffs();
                        xs[i] = m.x();
                        ys[i] = m.y();
                        zs[i] = m.z();
                        alphas[i] = this->opacity[row];
                        sxs[i] = s.x();
                        sys[i] = s.y();
                        szs[i] = s.z();
                        qxs[i] = q[0];
                        qys[i] = q[1];
                        qzs[i] = q[2];
                        qws[i] = q[3];
                        const float* sh_row = this->sh.data() + row * this->sh_size;
                        rs[i] = sh_row[0];
                        gs[i] = sh_row[1];
                        bs[i] = sh_row[2];
                        if (sh_rest_count > 0) {
                            std::copy_n(sh_row + 3, sh_rest_count, sh_rest.data() + i * sh_rest_count);
                        }
                    }
                }
            },
            workers
        );
        return out;
    }
};

class GaussianCloud {
public:
    explicit GaussianCloud(const WorkingCloud& cloud) : cloud_(cloud) {}

    inline size_t kdtree_get_point_count() const { return this->cloud_.size(); }
    inline float kdtree_get_pt(size_t i, int32_t d) const { return this->cloud_.mean[i][d]; }
    template<class BBOX>
    bool kdtree_get_bbox(BBOX&) const {
        return false;
    }

private:
    const WorkingCloud& cloud_;
};

// Compact lossless double-precision Eigen GaussianCache (184 B/splat):
// drops redundant rotation_transpose (computed lazily via Eigen transpose expression),
// stores symmetric 3x3 covariance sigma in 6-element upper-triangular vector form,
// and precomputes the per-vertex sample_point in double precision.
struct GaussianCache {
    Eigen::Matrix3d rotation;
    Eigen::Matrix<double, 6, 1, Eigen::DontAlign> sigma_upper;
    Eigen::Vector3d sample_point;
    Eigen::Vector3d inv_diag;
    double log_det;
    double mass;
};
static_assert(sizeof(GaussianCache) == 184);

using KDTree =
    nanoflann::KDTreeSingleIndexAdaptor<nanoflann::L2_Simple_Adaptor<float, GaussianCloud>, GaussianCloud, 3>;

// https://repo-sam.inria.fr/fungraph/hierarchical-3d-gaussians/
// Exact same arithmetic as merge_gaussians while reusing a caller-owned SH scratch buffer
// to eliminate per-pair heap allocations and heap contention across parallel merge chunks.
static void merge_pair_into(
    const WorkingCloud& input,
    const std::array<uint32_t, 2>& idx,
    float scale_boost,
    WorkingCloud& dst,
    std::vector<float>& sh_buf
) {
    splat::Gaussian out; // Default-constructed: inline ShCoefficients, zero heap allocation.
    out.mean.setZero();
    Eigen::Matrix3f covariance = Eigen::Matrix3f::Zero();
    out.scale.setZero();
    out.opacity = 0.0f;
    std::fill_n(sh_buf.data(), input.sh_size, 0.0f);

    std::array<float, 2> weights {};
    float total_weight = 0.0f;

    for (size_t i = 0; i < idx.size(); ++i) {
        const uint32_t row = idx[i];
        weights[i] = Gaussian::area(input.scale[row]) * input.opacity[row];
        total_weight += weights[i];
    }

    if (total_weight > 0.0f && std::isfinite(total_weight)) {
        weights[0] /= total_weight;
        weights[1] /= total_weight;
    } else {
        weights = { 0.5f, 0.5f };
    }

    float* out_sh = sh_buf.data();
    for (size_t i = 0; i < idx.size(); ++i) {
        const uint32_t row = idx[i];
        const float w = weights[i];
        out.mean += input.mean[row] * w;
        const float* in_sh = input.sh.data() + static_cast<size_t>(row) * input.sh_size;
        for (size_t k = 0; k < input.sh_size; ++k) {
            out_sh[k] += in_sh[k] * w;
        }
    }

    for (size_t i = 0; i < idx.size(); ++i) {
        const uint32_t row = idx[i];
        const auto d = input.mean[row] - out.mean;
        covariance += weights[i] * (Gaussian::covariance(input.scale[row], input.rotation[row]) + d * d.transpose());
    }

    if (!covariance.allFinite()) {
        return;
    }
    out.set_covariance(covariance);
    out.scale *= scale_boost;
    const float out_area = out.area();
    out.opacity = (out_area > 0.0f && std::isfinite(out_area) && std::isfinite(total_weight))
                      ? (total_weight / out_area)
                      : (total_weight > 0.0f ? std::min(1.0f, 0.5f * (input.opacity[idx[0]] + input.opacity[idx[1]]))
                                             : 0.0f);

    if (out.opacity > 1.0f) {
        out.scale *= std::pow(out.opacity, 1.0f / 3.0f);
        out.opacity = 1.0f;
    }

    if (out.validate(OPACITY_PRUNE_THRESHOLD)) {
        dst.mean.push_back(out.mean);
        dst.scale.push_back(out.scale);
        dst.rotation.push_back(out.rotation);
        dst.opacity.push_back(out.opacity);
        dst.sh.insert(dst.sh.end(), out_sh, out_sh + input.sh_size);
    }
}

static Eigen::Matrix3d sigma_from_rotation_variances(
    const Eigen::Matrix3d& rotation, const Eigen::Vector3d& variances
) {
    Eigen::Matrix3d s = Eigen::Matrix3d::Identity();

    s(0, 0) = variances.x();
    s(1, 1) = variances.y();
    s(2, 2) = variances.z();

    return rotation * s * rotation.transpose();
}

static void build_cache_range(
    const WorkingCloud& cloud, GaussianCache* caches, size_t begin, size_t end, const Eigen::Vector3d& sample0
) {
    const Eigen::Vector3d vector_one(1.0, 1.0, 1.0);
    const Eigen::Vector3d vector_eps(EPS_COV, EPS_COV, EPS_COV);

    for (size_t i = begin; i < end; ++i) {
        const auto rotation = cloud.rotation[i].cast<double>().toRotationMatrix();
        const Eigen::Vector3d scale = cloud.scale[i].cast<double>();
        const Eigen::Vector3d v = scale.cwiseMax(1e-12f).cwiseSquare() + vector_eps;
        const Eigen::Matrix3d s_mat = sigma_from_rotation_variances(rotation, v);
        Eigen::Matrix<double, 6, 1, Eigen::DontAlign> sigma_upper;
        sigma_upper << s_mat(0, 0),
            0.5 * (s_mat(0, 1) + s_mat(1, 0)),
            0.5 * (s_mat(0, 2) + s_mat(2, 0)),
            s_mat(1, 1),
            0.5 * (s_mat(1, 2) + s_mat(2, 1)),
            s_mat(2, 2);

        const Eigen::Vector3d u_mean = cloud.mean[i].cast<double>();
        const Eigen::Vector3d sample_point = u_mean + rotation * (v.cwiseSqrt().array() * sample0.array()).matrix();

        caches[i] = GaussianCache {
            .rotation = rotation,
            .sigma_upper = sigma_upper,
            .sample_point = sample_point,
            .inv_diag = vector_one.array() / v.array(),
            .log_det = v.array().log().sum(),
            .mass = TWO_PI_POW_1_5 * cloud.opacity[i] * scale.prod() + 1e-12
        };
    }
}

Eigen::Vector3d make_gaussian_sample0() {
    uint32_t seed = 0;
    auto rand = [&seed]() -> double {
        auto t = (seed += 0x6d2b79f5u);
        t = (t ^ (t >> 15)) * (t | 1u);
        t ^= t + (t ^ (t >> 7)) * (t | 61u);
        return static_cast<double>((t ^ (t >> 14)) >> 0) / 4294967296.0;
    };
    const auto u1 = std::max(rand(), 1e-12);
    const auto u2 = rand();
    const auto u3 = std::max(rand(), 1e-12);
    const auto u4 = rand();
    const auto r1 = std::sqrt(-2.0 * std::log(u1));
    const auto t1 = 2.0 * std::numbers::pi_v<double> * u2;
    const auto r2 = std::sqrt(-2.0 * std::log(u3));
    const auto t2 = 2.0 * std::numbers::pi_v<double> * u4;
    return Eigen::Vector3d(r1 * std::cos(t1), r1 * std::sin(t1), r2 * std::cos(t2));
}

inline double gauss_log_pdf_diagrot(
    const Eigen::Vector3d& v, const Eigen::Vector3d& m, const Eigen::Matrix3d& r, const Eigen::Vector3d& inv,
    double log_det
) noexcept {
    const Eigen::Vector3d d = v - m;
    const Eigen::Vector3d y = r.transpose() * d;
    const double quad = y.cwiseAbs2().dot(inv);
    return -0.5 * (3.0 * LOG_2PI + log_det + quad);
}

inline double log_add_exp(double a, double b) noexcept {
    if (-std::numeric_limits<double>::infinity() == a) {
        return b;
    }
    if (-std::numeric_limits<double>::infinity() == b) {
        return a;
    }
    const double m = std::max(a, b);
    return m + std::log1p(std::exp(-std::abs(a - b)));
}

inline double sh_squared_l2_distance(const float* u_sh, const float* v_sh, size_t sh_size) noexcept {
    double c_sh = 0.0;
    size_t k = 0;
    if (sh_size >= 8) {
        Eigen::Array<double, 8, 1> acc = Eigen::Array<double, 8, 1>::Zero();
        for (; k + 8 <= sh_size; k += 8) {
            const Eigen::Map<const Eigen::Array<float, 8, 1>, Eigen::Unaligned> u_vec(u_sh + k);
            const Eigen::Map<const Eigen::Array<float, 8, 1>, Eigen::Unaligned> v_vec(v_sh + k);
            const Eigen::Array<double, 8, 1> diff = (u_vec - v_vec).cast<double>();
            acc += diff.square();
        }
        c_sh = acc.sum();
    }
    for (; k < sh_size; ++k) {
        const double d = static_cast<double>(u_sh[k] - v_sh[k]);
        c_sh += d * d;
    }
    return c_sh;
}

// https://saliteta.github.io/NanoGS/
// 100% double-precision edge cost evaluation over [begin, end) with hoisted i-invariant loads,
// closed-form symmetric 3x3 covariance determinant, precomputed sample points, and Eigen-SIMD SH L2.
static void compute_edge_cost_range(
    const WorkingCloud& cloud,
    const GaussianCache* caches,
    double sample0_norm2,
    const EdgePair* edges,
    double* costs_out,
    size_t begin,
    size_t end
) noexcept {
    const size_t sh_size = cloud.sh_size;
    const float* sh_base = cloud.sh.data();
    const double self_base = -0.5 * (3.0 * LOG_2PI + sample0_norm2);

    uint32_t cached_i = std::numeric_limits<uint32_t>::max();
    Eigen::Vector3d u_mean = Eigen::Vector3d::Zero();
    const GaussianCache* cache_i_ptr = nullptr;
    double wi = 0.0;
    double log_ni_on_i = 0.0;
    const float* u_sh = nullptr;

    for (size_t e = begin; e < end; ++e) {
        const uint32_t i = edges[e].u;
        const uint32_t j = edges[e].v;

        if (i != cached_i) {
            cached_i = i;
            const auto& u_mean_f = cloud.mean[i];
            u_mean = Eigen::Vector3d(u_mean_f.x(), u_mean_f.y(), u_mean_f.z());
            cache_i_ptr = &caches[i];
            wi = cache_i_ptr->mass;
            log_ni_on_i = self_base - 0.5 * cache_i_ptr->log_det;
            u_sh = sh_base + static_cast<size_t>(i) * sh_size;
        }

        const auto& cache_i = *cache_i_ptr;
        const auto& cache_j = caches[j];
        const auto& v_mean_f = cloud.mean[j];
        const Eigen::Vector3d v_mean(v_mean_f.x(), v_mean_f.y(), v_mean_f.z());

        const double wj = cache_j.mass;
        double pi = wi / (wi + wj);
        pi = std::max(1e-12, std::min(1.0 - 1e-12, pi));
        const double pj = 1.0 - pi;
        const double log_pi = std::log(pi);
        const double log_pj = std::log(pj);

        // Exact identity: pi*(u - mm)(u - mm)^T + pj*(v - mm)(v - mm)^T == (pi * pj) * delta * delta^T.
        const double dx = u_mean.x() - v_mean.x();
        const double dy = u_mean.y() - v_mean.y();
        const double dz = u_mean.z() - v_mean.z();
        const double w_dd = pi * pj;
        const double wdx = w_dd * dx;
        const double wdy = w_dd * dy;
        const double wdz = w_dd * dz;

        const auto& si = cache_i.sigma_upper;
        const auto& sj = cache_j.sigma_upper;
        const double s00 = pi * si[0] + pj * sj[0] + wdx * dx + EPS_COV;
        const double s01 = pi * si[1] + pj * sj[1] + wdx * dy;
        const double s02 = pi * si[2] + pj * sj[2] + wdx * dz;
        const double s11 = pi * si[3] + pj * sj[3] + wdy * dy + EPS_COV;
        const double s12 = pi * si[4] + pj * sj[4] + wdy * dz;
        const double s22 = pi * si[5] + pj * sj[5] + wdz * dz + EPS_COV;

        const double det_raw =
            s00 * (s11 * s22 - s12 * s12) -
            s01 * (s01 * s22 - s12 * s02) +
            s02 * (s01 * s12 - s11 * s02);
        const double det_m = std::max(det_raw, 1e-30);
        const double log_det_m = std::log(det_m);
        // E_p[-log q_m] computed analytically as entropy of merged Gaussian
        const double ep_neg_log_q = 0.5 * (3.0 * LOG_2PI + log_det_m + 3.0);

        const double log_nj_on_j = self_base - 0.5 * cache_j.log_det;
        const double log_nj_on_i =
            gauss_log_pdf_diagrot(cache_i.sample_point, v_mean, cache_j.rotation, cache_j.inv_diag, cache_j.log_det);
        const double log_ni_on_j =
            gauss_log_pdf_diagrot(cache_j.sample_point, u_mean, cache_i.rotation, cache_i.inv_diag, cache_i.log_det);
        const double ei = log_add_exp(log_pi + log_ni_on_i, log_pj + log_nj_on_i);
        const double ej = log_add_exp(log_pi + log_ni_on_j, log_pj + log_nj_on_j);
        const double ep_log_p = pi * ei + pj * ej;

        const double geo = ep_log_p + ep_neg_log_q;
        const float* v_sh = sh_base + static_cast<size_t>(j) * sh_size;
        const double c_sh = sh_squared_l2_distance(u_sh, v_sh, sh_size);
        costs_out[e] = geo + c_sh;
    }
}

struct ReductionHooks {
    const std::atomic<size_t>* active_blocks = nullptr;
    std::function<void(size_t)> on_size_changed;
    bool retain_base_level = true;
};

size_t compute_helper_chunks(
    size_t work_items, const std::atomic<size_t>* active_blocks_ptr, size_t min_grain = 4096
) noexcept {
    auto& pool = utility::threading::default_pool();
    const size_t pool_threads = pool.thread_count();
    if (work_items < min_grain || pool_threads <= 1) {
        return 1;
    }
    const size_t active =
        active_blocks_ptr != nullptr ? std::max<size_t>(1, active_blocks_ptr->load(std::memory_order_relaxed)) : 1;
    const size_t target_chunks = (pool_threads + active - 1) / active;
    if (target_chunks <= 1) {
        return 1;
    }
    const size_t max_by_work = std::max<size_t>(1, work_items / min_grain);
    return std::clamp<size_t>(target_chunks, size_t { 1 }, std::min<size_t>(pool_threads, max_by_work));
}

void reduce_working_cloud_inplace(
    size_t id,
    WorkingCloud& current,
    size_t target_count,
    float scale_boost,
    const ReductionHooks& hooks
) {
    constexpr uint32_t knn_k = 16;
    const Eigen::Vector3d sample0 = make_gaussian_sample0();
    const double sample0_norm2 = sample0.squaredNorm();
    size_t step = 0;

    while (current.size() > target_count && step < MAX_REDUCE_STEPS) {
        const size_t n = current.size();
        if (n < 2) {
            break;
        }
        const uint32_t k_eff = static_cast<uint32_t>(
            std::min<size_t>(std::max<size_t>(1, knn_k), std::max<size_t>(1, n - 1))
        );
        const size_t query_count = std::min<size_t>(n, static_cast<size_t>(k_eff) + 1);
        const size_t max_pairs = n - target_count;
        const size_t reserve_per_point = std::min<size_t>(k_eff, 9);

        std::unique_ptr<EdgePair[]> edges;
        size_t edge_count = 0;

        // Scope KDTree so its index nodes are freed before build_cache, edge-cost evaluation, and sorting.
        {
            const size_t knn_chunks = compute_helper_chunks(n, hooks.active_blocks);
            const uint32_t kd_build_threads =
                (n >= 65536 && knn_chunks > 1) ? static_cast<uint32_t>(knn_chunks) : 1u;
            GaussianCloud cloud(current);
            KDTree tree(
                3, cloud,
                nanoflann::KDTreeSingleIndexAdaptorParams(
                    10, nanoflann::KDTreeSingleIndexAdaptorFlags::None, kd_build_threads
                )
            );

            constexpr size_t KNN_TILE = 4096;
            const size_t num_tiles = (n + KNN_TILE - 1) / KNN_TILE;
            const size_t workers = std::min(knn_chunks, num_tiles);
            std::vector<std::vector<EdgePair>> tile_edges(num_tiles);
            utility::threading::parallel_chunks(
                num_tiles,
                1,
                [&](size_t tb, size_t te) {
                    std::vector<uint32_t> local_indices(query_count);
                    std::vector<float> local_distances(query_count);
                    for (size_t t = tb; t < te; ++t) {
                        const size_t begin = t * KNN_TILE;
                        const size_t end = std::min(n, begin + KNN_TILE);
                        auto& local_edges = tile_edges[t];
                        local_edges.reserve((end - begin) * reserve_per_point);
                        for (size_t i = begin; i < end; ++i) {
                            const float query[3] = { current.mean[i].x(), current.mean[i].y(), current.mean[i].z() };
                            const auto result_count =
                                tree.knnSearch(query, query_count, local_indices.data(), local_distances.data());
                            const size_t take =
                                std::min<size_t>(k_eff, result_count > 0 ? result_count - 1 : size_t { 0 });
                            for (size_t j = 0; j < take; ++j) {
                                const uint32_t neighbor = local_indices[j + 1];
                                if (neighbor <= i) {
                                    continue;
                                }
                                local_edges.push_back(EdgePair { static_cast<uint32_t>(i), neighbor });
                            }
                        }
                    }
                },
                workers
            );

            std::vector<size_t> tile_offsets(num_tiles + 1, 0);
            for (size_t t = 0; t < num_tiles; ++t) {
                tile_offsets[t + 1] = tile_offsets[t] + tile_edges[t].size();
            }
            edge_count = tile_offsets[num_tiles];
            if (edge_count > 0) {
                edges = std::make_unique_for_overwrite<EdgePair[]>(edge_count);
                utility::threading::parallel_chunks(
                    num_tiles,
                    1,
                    [&](size_t tb, size_t te) {
                        for (size_t t = tb; t < te; ++t) {
                            const auto& src = tile_edges[t];
                            if (!src.empty()) {
                                std::copy_n(src.data(), src.size(), edges.get() + tile_offsets[t]);
                            }
                            std::vector<EdgePair>().swap(tile_edges[t]);
                        }
                    },
                    workers
                );
            }
        }

        if (edge_count == 0) {
            break;
        }

        // Compute edge costs, then immediately release GaussianCache before sorting.
        auto costs = std::make_unique_for_overwrite<double[]>(edge_count);
        {
            auto caches = std::make_unique_for_overwrite<GaussianCache[]>(n);
            const size_t cache_chunks = compute_helper_chunks(n, hooks.active_blocks);
            const size_t cache_grain = std::max<size_t>(1, (n + cache_chunks - 1) / cache_chunks);
            utility::threading::parallel_chunks(
                n,
                cache_grain,
                [&](size_t begin, size_t end) { build_cache_range(current, caches.get(), begin, end, sample0); },
                cache_chunks
            );

            const size_t cost_chunks = compute_helper_chunks(edge_count, hooks.active_blocks);
            const size_t tile_size =
                cost_chunks <= 1
                    ? edge_count
                    : std::min<size_t>(
                          size_t { 16384 },
                          std::max<size_t>(size_t { 4096 }, (edge_count + cost_chunks - 1) / cost_chunks)
                      );
            utility::threading::parallel_chunks(
                edge_count,
                tile_size,
                [&](size_t begin, size_t end) {
                    compute_edge_cost_range(
                        current, caches.get(), sample0_norm2, edges.get(), costs.get(), begin, end
                    );
                },
                cost_chunks
            );
        }

        // Pack finite edges into 16-byte SortEntry { key, u, v } in strictly ascending edge order so
        // LSD radix sort preserves exact tie-breaking, then free costs & edges before sorting.
        const size_t filter_chunks = compute_helper_chunks(edge_count, hooks.active_blocks);
        std::vector<size_t> chunk_offsets(filter_chunks + 1, 0);
        utility::threading::parallel_chunks(
            filter_chunks,
            1,
            [&](size_t cb, size_t ce) {
                const double* cost_ptr = costs.get();
                for (size_t c = cb; c < ce; ++c) {
                    const size_t begin = (edge_count * c) / filter_chunks;
                    const size_t end = (edge_count * (c + 1)) / filter_chunks;
                    size_t cnt = 0;
                    for (size_t e = begin; e < end; ++e) {
                        cnt += std::isfinite(cost_ptr[e]) ? size_t { 1 } : size_t { 0 };
                    }
                    chunk_offsets[c + 1] = cnt;
                }
            },
            filter_chunks
        );
        for (size_t c = 0; c < filter_chunks; ++c) {
            chunk_offsets[c + 1] += chunk_offsets[c];
        }
        const size_t finite_count = chunk_offsets[filter_chunks];
        std::unique_ptr<SortEntry[]> entries;
        if (finite_count > 0) {
            entries = std::make_unique_for_overwrite<SortEntry[]>(finite_count);
            utility::threading::parallel_chunks(
                filter_chunks,
                1,
                [&](size_t cb, size_t ce) {
                    const double* cost_ptr = costs.get();
                    const EdgePair* edges_ptr = edges.get();
                    SortEntry* out = entries.get();
                    for (size_t c = cb; c < ce; ++c) {
                        const size_t begin = (edge_count * c) / filter_chunks;
                        const size_t end = (edge_count * (c + 1)) / filter_chunks;
                        size_t pos = chunk_offsets[c];
                        for (size_t e = begin; e < end; ++e) {
                            const double val = cost_ptr[e];
                            if (std::isfinite(val)) {
                                const auto [u, v] = edges_ptr[e];
                                out[pos++] = SortEntry { utility::double_to_sortable_key(val), u, v };
                            }
                        }
                    }
                },
                filter_chunks
            );
        }

        // Release both costs and edges immediately before allocating the ping-pong radix scratch buffer.
        costs.reset();
        edges.reset();

        std::unique_ptr<SortEntry[]> scratch;
        SortEntry* sorted_entries = entries.get();
        if (finite_count > 0) {
            if (finite_count < 16384) {
                std::stable_sort(
                    sorted_entries, sorted_entries + finite_count,
                    [](const SortEntry& lhs, const SortEntry& rhs) noexcept { return lhs.key < rhs.key; }
                );
            } else {
                scratch = std::make_unique_for_overwrite<SortEntry[]>(finite_count);
                const size_t sort_chunks = compute_helper_chunks(finite_count, hooks.active_blocks);
                sorted_entries = utility::radix_sort<64>(
                    std::span(entries.get(), finite_count),
                    std::span(scratch.get(), finite_count),
                    [](const SortEntry& e) noexcept { return e.key; },
                    sort_chunks
                )
                                     .data();
                if (sorted_entries == entries.get()) {
                    scratch.reset();
                } else {
                    entries.reset();
                }
            }
        }

        // Select disjoint greedy pairs directly from the sequential sorted SortEntry stream.
        std::vector<uint8_t> used(n, 0);
        std::vector<EdgePair> pairs;
        if (finite_count > 0) {
            pairs.reserve(std::min(max_pairs, n / 2));
            uint8_t* used_ptr = used.data();
            for (size_t k = 0; k < finite_count; ++k) {
                if (k + 16 < finite_count) {
                    prefetch_read(&used_ptr[sorted_entries[k + 16].u]);
                    prefetch_read(&used_ptr[sorted_entries[k + 16].v]);
                }
                const uint32_t u = sorted_entries[k].u;
                const uint32_t v = sorted_entries[k].v;
                if (used_ptr[u] || used_ptr[v]) {
                    continue;
                }
                used_ptr[u] = 1;
                used_ptr[v] = 1;
                pairs.push_back(EdgePair { u, v });
                if (pairs.size() >= max_pairs) {
                    break;
                }
            }
        }

        // Release sorted entries before allocating the next WorkingCloud.
        entries.reset();
        scratch.reset();

        // Merge pairs and compact unused Gaussians in deterministic order.
        WorkingCloud generated(current.sh_degree);
        const size_t unused_count = n - pairs.size() * 2;
        const size_t merge_chunks =
            pairs.size() >= 2048 ? compute_helper_chunks(pairs.size(), hooks.active_blocks, 1024) : size_t { 1 };

        size_t total_merged = 0;
        if (pairs.size() >= 2048 && merge_chunks > 1) {
            std::vector<WorkingCloud> chunk_clouds(merge_chunks);
            for (size_t c = 0; c < merge_chunks; ++c) {
                chunk_clouds[c] = WorkingCloud(current.sh_degree);
            }
            utility::threading::parallel_chunks(
                merge_chunks,
                1,
                [&](size_t cb, size_t ce) {
                    std::vector<float> sh_buf(current.sh_size);
                    for (size_t c = cb; c < ce; ++c) {
                        const size_t begin = (pairs.size() * c) / merge_chunks;
                        const size_t end = (pairs.size() * (c + 1)) / merge_chunks;
                        auto& dst = chunk_clouds[c];
                        dst.reserve(end - begin);
                        for (size_t p = begin; p < end; ++p) {
                            const auto [u, v] = pairs[p];
                            merge_pair_into(current, { u, v }, scale_boost, dst, sh_buf);
                        }
                    }
                },
                merge_chunks
            );
            std::vector<size_t> merged_offsets(merge_chunks + 1, 0);
            for (size_t c = 0; c < merge_chunks; ++c) {
                merged_offsets[c + 1] = merged_offsets[c] + chunk_clouds[c].size();
            }
            total_merged = merged_offsets[merge_chunks];
            generated.resize(total_merged + unused_count);
            utility::threading::parallel_chunks(
                merge_chunks,
                1,
                [&](size_t cb, size_t ce) {
                    for (size_t c = cb; c < ce; ++c) {
                        const auto& src = chunk_clouds[c];
                        const size_t count = src.size();
                        if (count > 0) {
                            const size_t dst = merged_offsets[c];
                            std::copy_n(src.mean.data(), count, generated.mean.data() + dst);
                            std::copy_n(src.scale.data(), count, generated.scale.data() + dst);
                            std::copy_n(src.rotation.data(), count, generated.rotation.data() + dst);
                            std::copy_n(src.opacity.data(), count, generated.opacity.data() + dst);
                            std::copy_n(
                                src.sh.data(), count * src.sh_size, generated.sh.data() + dst * generated.sh_size
                            );
                        }
                        chunk_clouds[c] = WorkingCloud(current.sh_degree);
                    }
                },
                merge_chunks
            );
        } else {
            generated.reserve(n - pairs.size());
            std::vector<float> sh_buf(current.sh_size);
            for (const auto& [u, v] : pairs) {
                merge_pair_into(current, { u, v }, scale_boost, generated, sh_buf);
            }
            total_merged = generated.size();
            if (unused_count > 0) {
                generated.resize(total_merged + unused_count);
            }
        }

        // Keep unused Gaussians (parallelized via per-chunk counts + deterministic prefix offsets).
        if (unused_count > 0) {
            const size_t compact_chunks = compute_helper_chunks(n, hooks.active_blocks);
            std::vector<size_t> unused_offsets(compact_chunks + 1, 0);
            utility::threading::parallel_chunks(
                compact_chunks,
                1,
                [&](size_t cb, size_t ce) {
                    const uint8_t* u_ptr = used.data();
                    for (size_t c = cb; c < ce; ++c) {
                        const size_t begin = (n * c) / compact_chunks;
                        const size_t end = (n * (c + 1)) / compact_chunks;
                        size_t cnt = 0;
                        for (size_t i = begin; i < end; ++i) {
                            cnt += (u_ptr[i] == 0) ? size_t { 1 } : size_t { 0 };
                        }
                        unused_offsets[c + 1] = cnt;
                    }
                },
                compact_chunks
            );
            for (size_t c = 0; c < compact_chunks; ++c) {
                unused_offsets[c + 1] += unused_offsets[c];
            }
            assert(unused_offsets[compact_chunks] == unused_count);

            utility::threading::parallel_chunks(
                compact_chunks,
                1,
                [&](size_t cb, size_t ce) {
                    const size_t sh_sz = current.sh_size;
                    const uint8_t* u_ptr = used.data();
                    const float* src_sh = current.sh.data();
                    float* dst_sh = generated.sh.data();
                    for (size_t c = cb; c < ce; ++c) {
                        const size_t begin = (n * c) / compact_chunks;
                        const size_t end = (n * (c + 1)) / compact_chunks;
                        size_t dst = total_merged + unused_offsets[c];
                        for (size_t i = begin; i < end; ++i) {
                            if (u_ptr[i] == 0) {
                                generated.mean[dst] = current.mean[i];
                                generated.scale[dst] = current.scale[i];
                                generated.rotation[dst] = current.rotation[i];
                                generated.opacity[dst] = current.opacity[i];
                                std::copy_n(src_sh + i * sh_sz, sh_sz, dst_sh + dst * sh_sz);
                                ++dst;
                            }
                        }
                    }
                },
                compact_chunks
            );
        }

        current = std::move(generated);
        if (hooks.on_size_changed) {
            hooks.on_size_changed(current.size());
        }

        // Report blocks that need additional reduction passes.
        if (step >= MAX_REDUCE_STEPS / 2) {
            utility::logger().info(
                "block: ", id, ", step: ", step, ", required: ", target_count, ", current: ", current.size(),
                '(', utility::fixed(static_cast<double>(current.size()) / static_cast<double>(target_count) * 100.0),
                "%)"
            );
        }

        // cannot reduce any more...
        if (pairs.empty()) {
            break;
        }

        ++step;
    }
}

void generate_lod_impl(
    size_t id,
    SplatLod& lod,
    std::span<const lod::SplatLevelParameters> parameters,
    const ReductionHooks& hooks
) {
    const auto base_count = lod.splats.back().size();
    bool has_working = false;
    WorkingCloud working;
    std::shared_ptr<storage::TieredCache> cache;

    auto init_working = [&](Splat& current) {
        cache = current.table().cache() ? current.table().cache() : storage::TieredCache::current();
        working = WorkingCloud::from_pruned_splat(current, hooks.active_blocks);
        has_working = true;
        if (!hooks.retain_base_level) {
            current.clear();
        } else {
            current.demote_to_archive();
        }
        if (hooks.on_size_changed) {
            hooks.on_size_changed(working.size());
        }
        if (cache) {
            cache->evict_if_over_budget();
        }
    };

    auto push_working_level = [&]() {
        if (working.size() == 0) {
            return;
        }
        Splat reduced = working.to_splat(cache, hooks.active_blocks);
        reduced.demote_to_archive();
        lod.splats.push_back(std::move(reduced));
        if (cache) {
            cache->evict_if_over_budget();
        }
    };

    for (const auto& parameter : parameters) {
        const auto target_count =
            std::max<size_t>(static_cast<size_t>(std::floor(static_cast<double>(base_count) * parameter.precision)), 1);
        auto& current = lod.splats.back();
        if (current.size() > MIN_REDUCE_SIZE && target_count < current.size()) {
            if (!has_working) {
                init_working(current);
            } else {
                current.demote_to_archive();
                if (cache) {
                    cache->evict_if_over_budget();
                }
            }
            if (working.size() > 0) {
                reduce_working_cloud_inplace(id, working, target_count, parameter.scale_boost, hooks);
                push_working_level();
            }
        } else if (!has_working && !hooks.retain_base_level) {
            // Match unsplit AutoLod opacity-pruning parity even on <= 2000-row split leaves.
            init_working(current);
            push_working_level();
        }
        lod.levels.push_back(static_cast<uint32_t>(lod.splats.size() - 1));
    }
}

struct BlockLodResult {
    Eigen::AlignedBox3f bounds;
    SplatLod lod;
};

BlockLodResult run_block_lod(
    size_t index,
    Splat src_block,
    std::span<const lod::SplatLevelParameters> lod_parameters,
    const ReductionHooks& hooks
) {
    BlockLodResult result;
    result.bounds = src_block.bounding_box;
    src_block.restore_default_tiers();
    result.lod.splats.push_back(std::move(src_block));
    result.lod.levels.push_back(0);
    generate_lod_impl(index, result.lod, lod_parameters, hooks);
    for (auto& level_splat : result.lod.splats) {
        level_splat.demote_to_archive();
    }
    return result;
}

uint64_t compute_usable_lod_limit(
    const std::shared_ptr<storage::TieredCache>& cache,
    uint64_t active_lod_bytes
) noexcept {
    if (!cache || cache->budget().is_unlimited()) {
        return std::numeric_limits<uint64_t>::max();
    }
    const uint64_t limit = cache->budget().limit_bytes();
    // Reserve 20% headroom for C++ allocator, OS overhead, and active L1 cache pages.
    const uint64_t usable = (limit / 5) * 4 + ((limit % 5) * 4) / 5;
    const uint64_t total_reserved = cache->budget().reserved_bytes();
    const uint64_t other_reserved = total_reserved > active_lod_bytes ? (total_reserved - active_lod_bytes) : 0;
    return usable > other_reserved ? (usable - other_reserved) : 0;
}

struct BlockAdmissionGate {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<size_t> active_blocks { 0 };
    uint64_t active_lod_bytes = 0;
    size_t active_thread_tokens = 0;
    std::exception_ptr first_error;

    void release_accounting(size_t blocks_delta, uint64_t bytes_delta, size_t tokens_delta) noexcept {
        {
            std::lock_guard lock(this->mutex);
            if (blocks_delta > 0) {
                const size_t cur = this->active_blocks.load(std::memory_order_relaxed);
                this->active_blocks.store(cur > blocks_delta ? cur - blocks_delta : 0, std::memory_order_relaxed);
            }
            this->active_lod_bytes =
                this->active_lod_bytes > bytes_delta ? (this->active_lod_bytes - bytes_delta) : 0;
            this->active_thread_tokens =
                this->active_thread_tokens > tokens_delta ? (this->active_thread_tokens - tokens_delta) : 0;
        }
        this->cv.notify_all();
    }
};

struct AdmittedBlockLease {
    BlockAdmissionGate* gate = nullptr;
    std::shared_ptr<storage::TieredCache> cache;
    storage::ScopedReservation reservation;
    uint64_t tracked_bytes = 0;
    size_t tracked_tokens = 0;
    size_t attr_count = 0;

    AdmittedBlockLease() = default;
    AdmittedBlockLease(
        BlockAdmissionGate& g,
        std::shared_ptr<storage::TieredCache> c,
        uint64_t bytes,
        size_t tokens,
        size_t attrs
    ) noexcept
        : gate(&g), cache(std::move(c)), tracked_bytes(bytes), tracked_tokens(tokens), attr_count(attrs) {}

    AdmittedBlockLease(const AdmittedBlockLease&) = delete;
    AdmittedBlockLease& operator=(const AdmittedBlockLease&) = delete;

    AdmittedBlockLease(AdmittedBlockLease&& other) noexcept
        : gate(std::exchange(other.gate, nullptr)),
          cache(std::move(other.cache)),
          reservation(std::move(other.reservation)),
          tracked_bytes(std::exchange(other.tracked_bytes, 0)),
          tracked_tokens(std::exchange(other.tracked_tokens, 0)),
          attr_count(other.attr_count) {}

    AdmittedBlockLease& operator=(AdmittedBlockLease&& other) noexcept {
        if (this != &other) {
            this->release();
            this->gate = std::exchange(other.gate, nullptr);
            this->cache = std::move(other.cache);
            this->reservation = std::move(other.reservation);
            this->tracked_bytes = std::exchange(other.tracked_bytes, 0);
            this->tracked_tokens = std::exchange(other.tracked_tokens, 0);
            this->attr_count = other.attr_count;
        }
        return *this;
    }

    ~AdmittedBlockLease() noexcept { this->release(); }

    explicit operator bool() const noexcept { return this->gate != nullptr; }

    void shrink_to_rows(size_t cur_rows) noexcept {
        if (!this->gate) {
            return;
        }
        const uint64_t next_bytes = estimate_lod_bytes(cur_rows, this->attr_count);
        const size_t next_tokens = estimate_lod_thread_tokens(cur_rows);
        const uint64_t byte_delta =
            next_bytes < this->tracked_bytes ? (this->tracked_bytes - next_bytes) : 0;
        const size_t token_delta =
            next_tokens < this->tracked_tokens ? (this->tracked_tokens - next_tokens) : 0;
        if (byte_delta == 0 && token_delta == 0) {
            return;
        }
        if (byte_delta > 0) {
            this->tracked_bytes = next_bytes;
            this->reservation.shrink_to(next_bytes);
        }
        if (token_delta > 0) {
            this->tracked_tokens = next_tokens;
        }
        this->gate->release_accounting(0, byte_delta, token_delta);
    }

    void release() noexcept {
        if (!this->gate) {
            return;
        }
        auto* g = std::exchange(this->gate, nullptr);
        const uint64_t rem_bytes = std::exchange(this->tracked_bytes, 0);
        const size_t rem_tokens = std::exchange(this->tracked_tokens, 0);
        this->reservation.release();
        try {
            if (this->cache) {
                this->cache->evict_if_over_budget();
            }
        } catch (...) {
            // Best-effort eviction on scope exit.
        }
        g->release_accounting(1, rem_bytes, rem_tokens);
    }
};

AdmittedBlockLease admit_block(
    BlockAdmissionGate& gate,
    const std::shared_ptr<storage::TieredCache>& cache,
    uint64_t req,
    size_t req_tokens,
    size_t attr_count,
    size_t max_threads,
    size_t pool_threads,
    bool unlimited
) {
    {
        std::unique_lock lock(gate.mutex);
        while (!gate.first_error) {
            const size_t cur_active = gate.active_blocks.load(std::memory_order_relaxed);
            const bool slot_free = cur_active < max_threads;
            const bool tokens_ok =
                (cur_active == 0) || (gate.active_thread_tokens + req_tokens <= pool_threads);
            bool mem_ok = true;
            if (!unlimited && cur_active > 0) {
                const uint64_t usable = compute_usable_lod_limit(cache, gate.active_lod_bytes);
                if (gate.active_lod_bytes + req > usable) {
                    mem_ok = false;
                }
            }
            if (slot_free && tokens_ok && mem_ok) {
                break;
            }
            gate.cv.wait(lock);
        }
        if (gate.first_error) {
            return {};
        }
        gate.active_blocks.store(
            gate.active_blocks.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed
        );
        gate.active_lod_bytes += req;
        gate.active_thread_tokens += req_tokens;
    }

    AdmittedBlockLease lease(gate, cache, req, req_tokens, attr_count);
    if (!unlimited && req > 0) {
        lease.reservation = cache->budget().reserve_compute(req);
    }
    return lease;
}
} // namespace
} // namespace splat_transform::splat

namespace splat_transform::splat::lod {
BlockedSplat generate_blocked_lod(
    Splat input,
    std::span<const SplatLevelParameters> parameters,
    float precision,
    block::SplitNormal normal,
    bool retain_base_level
) {
    if (!(precision > 0 && precision <= 1) || parameters.empty()) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    BlockedSplat output;
    if (input.empty()) {
        output.splats.push_back(std::move(input));
        output.blocks.push_back(
            { Eigen::AlignedBox3f(Eigen::Vector3f::Zero(), Eigen::Vector3f::Zero()),
                std::vector<uint32_t>(parameters.size(), 0) }
        );
        return output;
    }
    const auto cache = input.table().cache() ? input.table().cache() : storage::TieredCache::current();
    input.prepare_lod();
    auto blocks = block::split(std::move(input), precision, normal);
    const auto lod_parameters = parameters.subspan(1);

    if (lod_parameters.empty()) {
        output.splats.reserve(blocks.size());
        output.blocks.reserve(blocks.size());
        for (size_t index = 0; index < blocks.size(); ++index) {
            Block block;
            block.bounds = blocks[index].bounding_box;
            block.references.push_back(static_cast<uint32_t>(output.splats.size()));
            blocks[index].demote_to_archive();
            output.splats.push_back(std::move(blocks[index]));
            output.blocks.push_back(std::move(block));
        }
        return output;
    }

    // Longest-Processing-Time-First execution order (descending size, tie-breaking by block index).
    // Results are still written into block_results[idx] so output ordering is 100% deterministic.
    std::vector<size_t> order(blocks.size());
    std::iota(order.begin(), order.end(), size_t { 0 });
    std::stable_sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) {
        return blocks[lhs].size() > blocks[rhs].size();
    });
    if (!order.empty()) {
        const size_t max_rows = blocks[order[0]].size();
        const size_t max_attrs = blocks[order[0]].attribute_count();
        warn_if_lod_block_exceeds_budget(cache, max_rows, max_attrs, retain_base_level);
    }

    auto& pool = utility::threading::default_pool();
    const size_t pool_threads = std::max<size_t>(1, pool.thread_count());
    const size_t max_threads = std::max<size_t>(1, std::min(pool_threads, blocks.size()));
    const bool unlimited = !cache || cache->budget().is_unlimited();

    std::vector<BlockLodResult> block_results(blocks.size());

    if (max_threads <= 1 || pool.owns_current_thread()) {
        // Single-worker or nested pool invocation: run blocks sequentially in LPT order;
        // each block still leverages intra-block parallelism on `pool` via work-helping TaskGroup.
        for (size_t idx : order) {
            const size_t attr_count = blocks[idx].attribute_count();
            const uint64_t req = estimate_lod_bytes(blocks[idx].size(), attr_count);
            storage::ScopedReservation reservation;
            if (!unlimited && req > 0) {
                reservation = cache->budget().reserve_compute(req);
            }
            ReductionHooks hooks;
            hooks.retain_base_level = retain_base_level;
            if (reservation) {
                hooks.on_size_changed = [&reservation, attr_count](size_t cur_rows) {
                    reservation.shrink_to(estimate_lod_bytes(cur_rows, attr_count));
                };
            }
            block_results[idx] = run_block_lod(idx, std::move(blocks[idx]), lod_parameters, hooks);
            reservation.release();
            if (cache) {
                cache->evict_if_over_budget();
            }
        }
    } else {
        // Coordinator-driven dynamic dispatch: waiting for memory & thread tokens happens on the
        // calling thread so idle ThreadPool workers stay 100% free to accelerate active blocks via
        // intra-block nested TaskGroup parallelism!
        BlockAdmissionGate gate;
        utility::threading::TaskGroup<void> tasks(pool, blocks.size());
        for (size_t idx : order) {
            const size_t attr_count = blocks[idx].attribute_count();
            const uint64_t req = estimate_lod_bytes(blocks[idx].size(), attr_count);
            const size_t req_tokens = estimate_lod_thread_tokens(blocks[idx].size());
            auto lease = admit_block(gate, cache, req, req_tokens, attr_count, max_threads, pool_threads, unlimited);
            if (!lease) {
                break;
            }
            tasks.submit(
                [&, index = idx](AdmittedBlockLease admitted) {
                    try {
                        ReductionHooks hooks;
                        hooks.active_blocks = &gate.active_blocks;
                        hooks.retain_base_level = retain_base_level;
                        hooks.on_size_changed = [&admitted](size_t cur_rows) {
                            admitted.shrink_to_rows(cur_rows);
                        };
                        block_results[index] = run_block_lod(index, std::move(blocks[index]), lod_parameters, hooks);
                    } catch (...) {
                        std::lock_guard lock(gate.mutex);
                        if (!gate.first_error) {
                            gate.first_error = std::current_exception();
                        }
                    }
                },
                std::move(lease)
            );
        }

        for (size_t t = 0; t < tasks.size(); ++t) {
            tasks.get(t);
        }
        if (gate.first_error) {
            std::rethrow_exception(gate.first_error);
        }
    }

    output.blocks.reserve(block_results.size());
    for (auto& entry : block_results) {
        Block block;
        block.bounds = entry.bounds;
        const auto base = static_cast<uint32_t>(output.splats.size());
        for (uint32_t ref : entry.lod.levels) {
            block.references.push_back(base + ref);
        }
        for (auto& level_splat : entry.lod.splats) {
            output.splats.push_back(std::move(level_splat));
        }
        output.blocks.push_back(std::move(block));
    }
    return output;
}

Splat generate_single_lod(Splat input, size_t target_count, block::SplitNormal normal) {
    if (input.empty()) {
        return input;
    }

    const size_t input_size = input.size();
    const size_t attr_count = input.attribute_count();
    const auto cache = input.table().cache() ? input.table().cache() : storage::TieredCache::current();
    const bool unlimited = !cache || cache->budget().is_unlimited();

    size_t b_max = AUTO_LOD_MAX_BLOCK_ROWS;
    if (!unlimited) {
        const uint64_t bytes_per_row = estimate_lod_bytes(1, attr_count);
        const uint64_t limit = cache->budget().limit_bytes();
        const uint64_t usable = (limit / 4) * 3 + ((limit % 4) * 3) / 4;
        b_max = static_cast<size_t>(std::clamp<uint64_t>(
            usable / bytes_per_row,
            static_cast<uint64_t>(AUTO_LOD_MIN_BLOCK_ROWS),
            static_cast<uint64_t>(AUTO_LOD_MAX_BLOCK_ROWS)
        ));
    }

    if (input_size <= MIN_REDUCE_SIZE || target_count >= input_size) {
        input.prepare_lod();
        input.restore_default_tiers();
        return input;
    }

    if (input_size <= b_max) {
        storage::ScopedReservation reservation;
        if (!unlimited) {
            warn_if_lod_block_exceeds_budget(cache, input_size, attr_count, /*retain_base_level=*/false);
            const uint64_t req = estimate_lod_bytes(input_size, attr_count);
            if (req > 0) {
                reservation = cache->budget().reserve_compute(req);
            }
        }

        WorkingCloud working = WorkingCloud::from_pruned_splat(input, nullptr, /*sanitize_scales=*/true);
        input.clear();
        if (cache) {
            cache->evict_if_over_budget();
        }
        if (reservation) {
            reservation.shrink_to(estimate_lod_bytes(working.size(), attr_count));
        }

        const size_t effective_target = std::max<size_t>(target_count, 1);
        if (working.size() > MIN_REDUCE_SIZE && effective_target < working.size()) {
            ReductionHooks hooks;
            if (reservation) {
                hooks.on_size_changed = [&reservation, attr_count](size_t cur_rows) {
                    reservation.shrink_to(estimate_lod_bytes(cur_rows, attr_count));
                };
            }
            reduce_working_cloud_inplace(0, working, effective_target, 1.0f, hooks);
        }

        Splat result = working.to_splat(cache);
        working = WorkingCloud();
        reservation.release();
        result.restore_default_tiers();
        return result;
    }

    const float block_precision = std::clamp(
        static_cast<float>(static_cast<double>(b_max) / static_cast<double>(input_size)), 1e-7f, 1.0f
    );
    const std::array levels {
        SplatLevelParameters { 1.0f, 1.0f },
        SplatLevelParameters {
            static_cast<float>(static_cast<double>(target_count) / static_cast<double>(input_size)), 1.0f }
    };
    auto blocked = generate_blocked_lod(
        std::move(input), levels, block_precision, normal, /*retain_base_level=*/false
    );
    std::vector<Splat> parts;
    parts.reserve(blocked.blocks.size());
    for (const auto& block : blocked.blocks) {
        parts.push_back(std::move(blocked.splats[block.references[1]]));
    }
    Splat result = splat::combine(std::move(parts));
    result.restore_default_tiers();
    return result;
}
} // namespace splat_transform::splat::lod
