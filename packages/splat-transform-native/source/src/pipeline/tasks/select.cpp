#include <pipeline/tasks/select.h>
#include "pipeline/data_support.h"
#include <codec/codec.h>
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace splat_transform::pipeline {
namespace {
std::vector<uint32_t> load_indices(const io::Json& config, const PathResolver& paths) {
    if (config.contains("indices") == config.contains("indicesPath")) {
        throw std::runtime_error("Select requires exactly one of indices and indicesPath");
    }
    if (config.contains("indices")) {
        return config.at("indices").get<std::vector<uint32_t>>();
    }
    const auto path = paths.resolve(config.at("indicesPath").get<std::string>());
    if (path.extension() == ".json") {
        const auto value = io::read_json(path);
        return (value.is_array() ? value : value.at("indices")).get<std::vector<uint32_t>>();
    }
    auto bytes = io::read_bytes(path);
    if (path.extension() == ".zst") {
        bytes = codec::zstd_decompress(bytes);
    }
    if (bytes.size() % sizeof(uint32_t)) {
        throw std::runtime_error("Select indicesPath byte length must be a multiple of 4");
    }
    const size_t count = bytes.size() / sizeof(uint32_t);
    std::vector<uint32_t> result(count);
    if constexpr (std::endian::native == std::endian::little) {
        if (count) {
            std::memcpy(result.data(), bytes.data(), bytes.size());
        }
    } else {
        io::ByteReader reader(bytes);
        for (auto& value : result) {
            value = reader.read<uint32_t>();
        }
    }
    io::Bytes().swap(bytes);
    return result;
}
} // namespace
void SelectTask::exec(const io::Json& config, TaskContext& context) const {
    const auto output = config.at("output").get<std::string>();
    const size_t source_count = context.splat_ptr(config)->size();
    const auto indices = load_indices(config, context.paths);
    for (uint32_t index : indices) {
        if (index >= source_count) {
            throw std::out_of_range("Select index out of range");
        }
    }
    auto reservation = storage::TieredCache::current()->budget().reserve_compute(
        static_cast<uint64_t>(indices.size()) * sizeof(uint32_t)
    );
    auto result = std::make_shared<splat::Splat>(context.select_splat(config, indices));
    single_block(*result);
    const auto count = result->size();
    context.set(config, std::move(result));
    utility::logger().info("selected -> key=\"", output, "\" count=", count);
}
} // namespace splat_transform::pipeline
