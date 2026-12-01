#pragma once
#include "cluster_schedule.h"
#include <spatial/clustering.h>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace splat_transform::spatial {
struct EmeansWorkspace {
    static constexpr size_t DEFAULT_CHUNK_ROWS = 65536;
    size_t capacity, stride, chunk_rows;
    size_t center_bytes, state_bytes, sum_bytes, bin_bytes, member_bytes, pair_bytes;
    size_t device_bytes;

    static EmeansWorkspace plan(size_t rows, size_t columns, size_t capacity, size_t max_chunk_rows, ClusterLimits limits);
    static EmeansWorkspace for_device(FeatureView points, size_t capacity, size_t max_chunk_rows = DEFAULT_CHUNK_ROWS);
};

class EmeansDispatchSize {
public:
    void reset(uint32_t entries, size_t stride, size_t chunk_rows);
    uint32_t rows() const { return this->rows_; }
    void observe(
        uint32_t submitted_rows, std::chrono::steady_clock::duration latency, std::chrono::steady_clock::duration blocked,
        bool shared_wait = false
    );

private:
    static constexpr uint32_t GROUP_ROWS = 128;
    uint32_t rows_ = GROUP_ROWS, max_rows_ = GROUP_ROWS;
    uint64_t terms_per_row_ = 0;
    double terms_per_ms_ = 0;
    int trend_ = 0;
};

class EmeansGpu {
public:
    using Split = std::array<uint32_t, 2>;
    using SplitSelector = std::vector<Split> (*)(std::span<const float>);
    // Pass a permutation of the point rows and weights in original row order.
    EmeansGpu(
        FeatureView points, std::span<const float> weights, std::span<const uint32_t> order, const EmeansWorkspace& workspace
    );
    ~EmeansGpu();
    void begin(const decltype(Clustering::centroids)& seeds);
    void batch(size_t first, size_t count, float alpha, bool closing);
    void revive(std::span<float> usage, SplitSelector choose);
    Clustering finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace splat_transform::spatial
