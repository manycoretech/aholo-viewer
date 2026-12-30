#pragma once
#include <gpu/context.h>
#include <io/file.h>
#include <io/json.h>
#include <pipeline/path_resolver.h>
#include <voxel/voxel.h>
#include <ankerl/unordered_dense.h>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace splat_transform::pipeline {
using SplatPtr = std::shared_ptr<splat::Splat>;
struct SingleFile {
    std::string name;
    std::variant<SplatPtr, std::string> content;
    bool preserve_order = false;
};
using Resource = std::variant<SplatPtr, std::vector<SingleFile>>;

struct TaskLivenessHint {
    bool active = false;
    ankerl::unordered_dense::set<std::string> auto_releases;
    ankerl::unordered_dense::set<std::string> next_step_uses;
    bool keep_voxel_cache = true;
    bool has_future_read = true;
};

class TaskContext {
public:
    explicit TaskContext(
        PathResolver paths = PathResolver(), ComputeBackend default_backend = ComputeBackend::Gpu
    );
    ~TaskContext();
    const PathResolver paths;
    ComputeBackend default_backend = ComputeBackend::Gpu;
    const Resource& input(const io::Json& config) const;
    const SplatPtr& splat_ptr(const io::Json& config) const;
    splat::Splat take_splat(const io::Json& config);
    splat::Splat select_splat(const io::Json& config, std::span<const uint32_t> indices);
    void set(const io::Json& config, Resource resource, bool inherit_grid = true);
    void geometry_changed(const io::Json& config);
    void begin_task(const io::Json& releases, TaskLivenessHint liveness = {});
    void finish_task();
    void record_voxel(const io::Json& config);
    void record_lod_metadata(const io::Json& config, const std::filesystem::path& path);
    const voxel::Occupancy* find_grid(const io::Json& config, voxel::GridSpec requested) const;
    const voxel::Occupancy& store_grid(const io::Json& config, voxel::Occupancy&& grid);

private:
    struct PathHash {
        size_t operator()(const std::filesystem::path& path) const noexcept {
            return std::filesystem::hash_value(path);
        }
    };
    struct Entry {
        Resource data;
        size_t source;
        size_t lineage;
    };
    struct ReadSource {
        size_t source_id;
        size_t root_lineage_id;
        uint64_t geometry_hash;
        bool has_hash = false;
    };
    struct CachedVoxelGrid {
        size_t lineage;
        voxel::Occupancy occupancy;
    };
    bool is_disposable(const io::Json& config, const std::string& name) const;
    void update_lod_metadata();
    ankerl::unordered_dense::map<std::string, Entry> resources_;
    ankerl::unordered_dense::set<std::string> releases_;
    ankerl::unordered_dense::set<std::string> written_;
    TaskLivenessHint liveness_;
    size_t next_source_ = 0;
    ankerl::unordered_dense::map<uint64_t, ReadSource> read_sources_;
    // Only ancestors can supply a grid. A grid built on a filtered branch
    // cannot describe a sibling or the original input.
    std::vector<size_t> parents_;
    // Source ID -> grids produced by this source and its derived resources.
    ankerl::unordered_dense::map<size_t, std::vector<std::unique_ptr<CachedVoxelGrid>>> voxel_cache_;
    ankerl::unordered_dense::map<std::filesystem::path, size_t, PathHash> voxel_outputs_;
    ankerl::unordered_dense::map<std::filesystem::path, size_t, PathHash> lod_outputs_;
};
} // namespace splat_transform::pipeline
