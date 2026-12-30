#include <pipeline/tasks/auto_chunk_lod.h>
#include "pipeline/lod_support.h"
#include <splat/splat_lod.h>
#include <utility/logger.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace splat_transform::pipeline {
using io::Json;
namespace {
struct ChunkLodLevel {
    float precision = 1.0f;
    float scale_boost = 1.0f;
    bool merged = false;
    bool permanent = false;
};

struct ChunkLodOptions {
    splat::lod::BackendType backend = splat::lod::BackendType::Gpu;
    splat::block::SplitNormal normal = splat::block::SplitNormal::None;
    std::string type;
    size_t max_count = 400000;
    std::vector<ChunkLodLevel> levels;
    std::vector<splat::lod::SplatLevelParameters> parameters;
};

ChunkLodOptions parse_chunk_lod_options(const Json& config, ComputeBackend default_backend) {
    ChunkLodOptions options;
    options.backend = lod_backend(config, default_backend);
    options.normal = split_normal(config);
    (void)config.at("input").get<std::string>();
    (void)config.at("output").get<std::string>();
    options.type = config.at("type").get<std::string>();
    if (options.type.empty()) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    options.max_count = max_chunk_count(config);
    const Json defaults = Json::array(
        { { { "precision", 1.0f }, { "scaleBoost", 1.0f } }, { { "precision", 0.5f }, { "scaleBoost", 1.0f } },
            { { "precision", 0.25f }, { "scaleBoost", 1.0f } },
            { { "precision", 0.05f }, { "scaleBoost", 1.01f }, { "permanent", true }, { "merged", true } },
            { { "precision", 0.01f }, { "scaleBoost", 1.02f }, { "permanent", true }, { "merged", true } } }
    );
    const auto levels = config.value("levels", defaults);
    if (!levels.is_array() || levels.empty()) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    options.levels.reserve(levels.size());
    options.parameters.reserve(levels.size());
    for (const auto& level : levels) {
        if (!level.is_object()) {
            throw std::runtime_error("Invalid LOD configuration");
        }
        const float precision = level.at("precision").get<float>();
        const float scale_boost = level.value("scaleBoost", 1.0f);
        const bool merged = level.value("merged", false);
        const bool permanent = level.value("permanent", false);
        if (!std::isfinite(precision) || !(precision > 0.0f && precision <= 1.0f) || !std::isfinite(scale_boost) ||
            !(scale_boost > 0.0f)) {
            throw std::runtime_error("Invalid LOD configuration");
        }
        options.levels.push_back({ precision, scale_boost, merged, permanent });
        options.parameters.push_back({ precision, scale_boost });
    }
    return options;
}

std::vector<SingleFile> chunk_lod(splat::Splat source, const ChunkLodOptions& options, float block_precision) {
    const auto& levels = options.levels;
    const auto& type = options.type;
    const auto source_count = source.size();
    const auto source_degree = source.sh_degree;
    const auto forward = splat::dense_bounds(source, 0.8f);
    auto& logger = utility::logger();
    logger.info("generate lod");
    auto elapsed = logger.time("generate elapsed");
    auto blocked = splat::lod::generate_blocked_lod(
        std::move(source), options.parameters, block_precision, options.normal, true, options.backend
    );
    elapsed.finish();
    struct Layout {
        size_t file;
        size_t offset;
        size_t count;
    };
    std::vector<std::optional<Layout>> layout(blocked.splats.size());
    std::vector<uint8_t> seen(blocked.splats.size(), 0);
    std::vector<SingleFile> files;
    for (size_t level = levels.size(); level-- > 0;) {
        if (!levels[level].merged) {
            continue;
        }
        std::vector<uint32_t> refs;
        for (const auto& block : blocked.blocks) {
            const auto ref = block.references[level];
            if (!layout.at(ref) && !seen[ref]) {
                seen[ref] = 1;
                refs.push_back(ref);
            }
        }
        if (refs.empty()) {
            continue;
        }
        std::vector<splat::Splat> parts;
        parts.reserve(refs.size());
        size_t offset = 0;
        for (auto ref : refs) {
            auto& part = blocked.splats[ref];
            layout[ref] = Layout { files.size(), offset, part.size() };
            offset += part.size();
            parts.push_back(std::move(part));
        }
        auto merged_chunk = std::make_shared<splat::Splat>(splat::combine(std::move(parts)));
        merged_chunk->demote_to_archive();
        storage::TieredCache::evict_current_if_over_budget();
        files.push_back({ "chunk_" + std::to_string(files.size()) + "." + type, std::move(merged_chunk), true });
    }
    for (uint32_t ref = 0; ref < blocked.splats.size(); ++ref) {
        if (layout[ref]) {
            continue;
        }
        layout[ref] = Layout { files.size(), 0, blocked.splats[ref].size() };
        auto chunk = std::make_shared<splat::Splat>(std::move(blocked.splats[ref]));
        chunk->demote_to_archive();
        storage::TieredCache::evict_current_if_over_budget();
        files.push_back({ "chunk_" + std::to_string(files.size()) + "." + type, std::move(chunk) });
    }
    Json tree = Json::array();
    std::vector<uint8_t> is_permanent(files.size(), 0);
    for (const auto& block : blocked.blocks) {
        Json lods = Json::array();
        for (size_t level = 0; level < levels.size(); ++level) {
            const auto& location = *layout.at(block.references[level]);
            lods.push_back({ { "file", location.file }, { "offset", location.offset }, { "count", location.count } });
            if (levels[level].permanent) {
                is_permanent[location.file] = 1;
            }
        }
        tree.push_back({ { "bound", io::bounds_json(block.bounds) }, { "lods", lods } });
    }
    std::vector<size_t> permanent;
    for (size_t file = 0; file < is_permanent.size(); ++file) {
        if (is_permanent[file]) {
            permanent.push_back(file);
        }
    }
    Json names = Json::array();
    for (const auto& file : files) {
        names.push_back(file.name);
    }
    logger.info("Total blocks: ", tree.size(), ", files: ", files.size());
    logger.info("Gaussian per level: ");
    size_t count_width = 0;
    for (size_t level = 0; level < levels.size(); ++level) {
        size_t count = 0;
        for (const auto& block : blocked.blocks) {
            count += layout.at(block.references[level])->count;
        }
        const auto count_text = std::to_string(count);
        count_width = std::max(count_width, count_text.size());
        logger.info(
            '\t', "Level ", level, std::setw(9), '(' + utility::fixed(levels[level].precision * 100) + "%)", ": ",
            std::setw(static_cast<int32_t>(count_width)), count_text, std::setw(9),
            '(' + utility::fixed(static_cast<float>(count) / source_count * 100) + "%)"
        );
    }
    Json meta { { "magicCode", 0x262834 }, { "type", "lod-splat" }, { "version", "1.0" }, { "counts", source_count },
        { "shDegree", source_degree }, { "levels", levels.size() }, { "forwardBox", io::bounds_json(forward) },
        { "files", names }, { "permanentFiles", permanent }, { "tree", tree } };
    files.insert(files.begin(), { "lod-meta.json", meta.dump() });
    return files;
}
} // namespace
bool AutoChunkLodTask::requires_gpu(const Json& config, const TaskContext& context) const {
    return splat::lod::requires_gpu(lod_backend(config, context.default_backend));
}
void AutoChunkLodTask::exec(const Json& config, TaskContext& context) const {
    const auto options = parse_chunk_lod_options(config, context.default_backend);
    const auto input_name = config.at("input").get<std::string>();
    const auto& input_ptr = context.splat_ptr(config);
    const size_t source_count = input_ptr->size();
    const float block_precision =
        source_count ? std::min(1.0f, static_cast<float>(options.max_count) / static_cast<float>(source_count)) : 1.0f;
    if (!(block_precision > 0.0f && block_precision <= 1.0f)) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    utility::logger().info("loaded -> \"", input_name, '"');
    context.set(config, chunk_lod(context.take_splat(config), options, block_precision), false);
}
} // namespace splat_transform::pipeline
