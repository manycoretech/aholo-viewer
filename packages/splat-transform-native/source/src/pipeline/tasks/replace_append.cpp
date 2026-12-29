#include <pipeline/tasks/replace_append.h>
#include "pipeline/data_support.h"
#include <utility/logger.h>
#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace splat_transform::pipeline {
namespace {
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
} // namespace

void ReplaceAppendTask::exec(const io::Json& config, TaskContext& context) const {
    const auto output = config.at("output").get<std::string>();
    const auto& source_ref = *context.splat_ptr(config);
    const auto patch_config = io::Json { { "input", config.at("patch") } };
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
    for (size_t i = 0; i < indices.size(); ++i) {
        replacements.emplace_back(indices[i], static_cast<uint32_t>(i));
    }
    std::stable_sort(replacements.begin(), replacements.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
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
} // namespace splat_transform::pipeline
