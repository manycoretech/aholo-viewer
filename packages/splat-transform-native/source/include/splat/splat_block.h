#pragma once
#include <splat/splat.h>
#include <cstdint>
#include <vector>

namespace splat_transform::splat::block {
enum class SplitNormal : uint8_t {
    None,
    X,
    Y,
    Z
};
// Consume the input and partition it into spatially compact tiered blocks.
std::vector<Splat> split(Splat&& input, float precision, SplitNormal normal, bool compute_leaf_bounds = true);
} // namespace splat_transform::splat::block
