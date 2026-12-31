export module splat_transform.pipeline.tasks_lod;

import std;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io;
import splat_transform.pipeline.context;

namespace splat_transform::pipeline {
using io::Json;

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

ChunkLodOptions parse_chunk_lod_options(const Json& config, splat::lod::BackendType default_backend) {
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

export class AutoLodTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto backend = lod_backend(config, context.default_backend);
        const auto normal = split_normal(config);
        const auto input_name = config.at("input").get<std::string>();
        const auto output_name = config.at("output").get<std::string>();
        const auto& input_ptr = context.splat_ptr(config);
        auto& logger = utility::logger();
        logger.info("loaded -> \"", input_name, '"');
        const auto target = target_count(*input_ptr, config, 0.3f, std::numeric_limits<float>::infinity());
        auto data = context.take_splat(config);
        auto result = std::make_shared<splat::Splat>(
            splat::lod::generate_single_lod(std::move(data), target, normal, backend)
        );
        logger.info(
            "result -> ", result->size(), '(',
            utility::fixed(target ? static_cast<float>(result->size()) / target * 100 : 0.0f), "%)"
        );
        context.set(config, std::move(result), false);
        logger.info("stored -> key=\"", output_name, '"');
    }

    bool requires_gpu(const io::Json& config, const TaskContext& context) const override {
        return splat::lod::requires_gpu(lod_backend(config, context.default_backend));
    }
};

export class AutoChunkLodTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto options = parse_chunk_lod_options(config, context.default_backend);
        const auto input_name = config.at("input").get<std::string>();
        const auto& input_ptr = context.splat_ptr(config);
        const size_t source_count = input_ptr->size();
        const float block_precision =
            source_count ? std::min(1.0f, static_cast<float>(options.max_count) / static_cast<float>(source_count))
                         : 1.0f;
        if (!(block_precision > 0.0f && block_precision <= 1.0f)) {
            throw std::runtime_error("Invalid LOD configuration");
        }
        utility::logger().info("loaded -> \"", input_name, '"');
        context.set(config, chunk_lod(context.take_splat(config), options, block_precision), false);
    }

    bool requires_gpu(const io::Json& config, const TaskContext& context) const override {
        return splat::lod::requires_gpu(lod_backend(config, context.default_backend));
    }
};

export class SplitTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto max_count = max_chunk_count(config);
        const auto normal = split_normal(config);
        const auto ext = config.at("type").get<std::string>();
        auto data = context.take_splat(config);
        const auto count = data.size();
        auto& logger = utility::logger();
        logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
        logger.info("block precision -> ", max_count);
        logger.info("splitting splat");
        auto elapsed = logger.time("split elapsed");
        const float precision =
            count ? std::min(1.0f, static_cast<float>(max_count) / static_cast<float>(count)) : 1.0f;
        if (!(precision > 0.0f && precision <= 1.0f)) {
            throw std::runtime_error("Invalid LOD configuration");
        }
        if (!data.empty() && precision < 1.0f) {
            data.compute_bounding_box();
        }
        auto splats = splat::block::split(std::move(data), precision, normal, false);
        elapsed.finish();
        std::vector<SingleFile> files;
        files.reserve(splats.size());
        for (size_t i = 0; i < splats.size(); ++i) {
            auto chunk = std::make_shared<splat::Splat>(std::move(splats[i]));
            chunk->demote_to_archive();
            storage::TieredCache::evict_current_if_over_budget();
            files.push_back({ "block_" + std::to_string(i) + "." + ext, std::move(chunk) });
        }
        context.set(config, std::move(files));
    }
};

export class FlexLodTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        auto data = context.take_splat(config);
        auto& logger = utility::logger();
        logger.info("loaded -> \"", config.at("input").get<std::string>(), '"');
        const size_t count = data.size();
        const auto target = target_count(data, config, 0.3f, std::numeric_limits<float>::infinity());
        auto cache = storage::TieredCache::current();
        auto scratch_reservation =
            cache->budget().reserve_compute(static_cast<uint64_t>(count) * (sizeof(float) + sizeof(uint32_t)));
        auto bytes = io::read_bytes(context.paths.resolve(config.at("scorePath").get<std::string>()));
        if (bytes.size() < count * sizeof(float)) {
            throw std::runtime_error("Score file is smaller than input splat count");
        }
        std::vector<float> scores(count);
        if (count) {
            if constexpr (std::endian::native == std::endian::little) {
                std::memcpy(scores.data(), bytes.data(), count * sizeof(float));
            } else {
                io::ByteReader reader(bytes);
                for (auto& value : scores) {
                    value = reader.read<float>();
                }
            }
        }
        // Free raw score file bytes immediately after decoding scores.
        io::Bytes().swap(bytes);
        std::vector<uint32_t> indices(count);
        std::ranges::iota(indices, 0u);
        if (target < count) {
            std::ranges::nth_element(
                indices, indices.begin() + static_cast<ptrdiff_t>(target),
                [&](uint32_t a, uint32_t b) { return scores[a] != scores[b] ? scores[a] > scores[b] : a < b; }
            );
            indices.resize(target);
            indices.shrink_to_fit();
        }
        std::vector<float>().swap(scores);
        scratch_reservation.shrink_to(static_cast<uint64_t>(target) * sizeof(uint32_t));
        if (target < count) {
            std::ranges::sort(indices);
        }
        if (config.contains("originalIndices")) {
            const auto path = context.paths.resolve(config.at("originalIndices").get<std::string>());
            if constexpr (std::endian::native == std::endian::little) {
                io::write_bytes(path, std::as_bytes(std::span(indices)));
            } else {
                io::Bytes output;
                output.reserve(indices.size() * sizeof(uint32_t));
                for (auto index : indices) {
                    io::append(output, index);
                }
                io::write_bytes(path, output);
            }
            logger.info("original indices saved -> \"", path.string(), '"');
        }
        context.set(config, std::make_shared<splat::Splat>(std::move(data).select(indices)));
        logger.info("stored -> key=\"", config.at("output").get<std::string>(), '"');
    }
};

export class ExtractLodLevelTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto output = config.at("output").get<std::string>();
        const auto level = config.at("level").get<size_t>();
        const auto* bundle = std::get_if<std::vector<SingleFile>>(&context.input(config));
        if (!bundle) {
            throw std::runtime_error("ExtractLodLevel requires an in-memory LOD bundle");
        }
        const std::string* metadata = nullptr;
        ankerl::unordered_dense::map<std::string, splat::Splat*> chunks;
        for (const auto& file : *bundle) {
            if (file.name == "lod-meta.json") {
                metadata = std::get_if<std::string>(&file.content);
            } else if (const auto* data = std::get_if<SplatPtr>(&file.content)) {
                chunks.emplace(file.name, data->get());
            }
        }
        if (!metadata) {
            throw std::runtime_error("ExtractLodLevel lod-meta.json is missing");
        }
        const auto meta = Json::parse(*metadata);
        const auto levels = meta.at("levels").get<size_t>();
        const auto degree = std::min(meta.at("shDegree").get<uint32_t>(), splat::MAX_SH_DEGREE);
        if (level >= levels) {
            throw std::runtime_error("ExtractLodLevel level is out of range");
        }
        const auto& files = meta.at("files");
        const auto& tree = meta.at("tree");
        struct Range {
            splat::Splat* data;
            size_t offset;
            size_t count;
        };
        std::vector<Range> ranges;
        ranges.reserve(tree.size());
        ankerl::unordered_dense::map<splat::Splat*, size_t> last_use;
        size_t total = 0;
        for (const auto& node : tree) {
            const auto& ref = node.at("lods").at(level);
            auto* data = chunks.at(files.at(ref.at("file").get<size_t>()).get<std::string>());
            const auto offset = ref.at("offset").get<size_t>();
            const auto count = ref.at("count").get<size_t>();
            if (offset > data->size() || count > data->size() - offset) {
                throw std::runtime_error("ExtractLodLevel interval exceeds chunk bounds");
            }
            last_use[data] = ranges.size();
            total += count;
            ranges.push_back({ data, offset, count });
        }
        auto result = std::make_shared<splat::Splat>(total, degree);
        size_t dst_row = 0;
        for (size_t idx = 0; idx < ranges.size(); ++idx) {
            const auto& range = ranges[idx];
            if (range.count) {
                for (const uint32_t mask : { splat::ColHot, splat::ColShape, splat::ColColor, splat::ColSH }) {
                    copy_partition_range(*range.data, range.offset, *result, dst_row, range.count, mask);
                }
                dst_row += range.count;
            }
            if (last_use[range.data] == idx) {
                range.data->demote_to_archive();
                storage::TieredCache::evict_current_if_over_budget();
            }
        }
        single_block(*result);
        context.set(config, std::move(result));
        utility::logger().info("extracted L", level, " -> \"", output, "\" count=", total, " SH=", degree);
    }
};
} // namespace splat_transform::pipeline
