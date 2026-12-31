module;
#include <xxhash.h>

export module splat_transform.pipeline.context;

import std;
import splat_transform.third_party.eigen;
import splat_transform.third_party.json;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu.backend;
import splat_transform.splat;
import splat_transform.io;
import splat_transform.voxel;

namespace splat_transform::pipeline {
export class PathResolver {
public:
    // An empty pipeline filename denotes stdin or a config supplied in memory.
    explicit PathResolver(const io::Json& config = io::Json::object(), const std::filesystem::path& pipeline_file = {})
        : work_dir_(std::filesystem::current_path()),
          pipeline_dir_(
              pipeline_file.empty() ? this->work_dir_ : std::filesystem::absolute(pipeline_file).parent_path()
          ) {
        auto version = config.value("version", 2);
        if (version != 1 && version != 2) {
            utility::logger().warn("Unrecognized pipeline version ", version, ". Using version 2.");
            version = 2;
        }
        const auto default_base = version == 2 && !pipeline_file.empty() ? "pipelineDir" : "workDir";
        auto base = config.value<std::string_view>("base", default_base);
        if (base != "pipelineDir" && base != "workDir") {
            utility::logger().warn("Unrecognized pipeline base ", base, ". Using pipelineDir.");
            base = "pipelineDir";
        }
        this->use_pipeline_dir_ = base == "pipelineDir";
    }

    std::filesystem::path resolve(const std::string& path) const {
        if (path.empty()) {
            return {};
        }
        constexpr std::string_view WORK_DIR = "${workDir}";
        constexpr std::string_view PIPELINE_DIR = "${pipelineDir}";
        std::string_view rest(path);
        std::string expanded;
        for (auto start = rest.find("${"); start != rest.npos; start = rest.find("${")) {
            expanded.append(rest.substr(0, start));
            rest.remove_prefix(start);
            if (rest.starts_with(WORK_DIR)) {
                expanded += io::path_utf8(this->work_dir_);
                rest.remove_prefix(WORK_DIR.size());
            } else if (rest.starts_with(PIPELINE_DIR)) {
                expanded += io::path_utf8(this->pipeline_dir_);
                rest.remove_prefix(PIPELINE_DIR.size());
            } else {
                expanded += "${";
                rest.remove_prefix(2);
            }
        }
        expanded.append(rest);
        const auto& base = this->use_pipeline_dir_ ? this->pipeline_dir_ : this->work_dir_;
        return std::filesystem::absolute(base / io::utf8_path(expanded)).lexically_normal();
    }

    const std::filesystem::path& work_dir() const { return this->work_dir_; }
    const std::filesystem::path& pipeline_dir() const { return this->pipeline_dir_; }

private:
    std::filesystem::path work_dir_;
    std::filesystem::path pipeline_dir_;
    bool use_pipeline_dir_;
};

export using SplatPtr = std::shared_ptr<splat::Splat>;
export struct SingleFile {
    std::string name;
    std::variant<SplatPtr, std::string> content;
    bool preserve_order = false;
};
export using Resource = std::variant<SplatPtr, std::vector<SingleFile>>;

export struct TaskLivenessHint {
    bool active = false;
    ankerl::unordered_dense::set<std::string> auto_releases;
    ankerl::unordered_dense::set<std::string> next_step_uses;
    bool keep_voxel_cache = true;
    bool has_future_read = true;
};

inline constexpr size_t NO_LINEAGE = std::numeric_limits<size_t>::max();

template<typename Map, typename Predicate>
void erase_if_map(Map& map, Predicate&& predicate) {
    for (auto it = map.begin(); it != map.end();) {
        if (predicate(*it)) {
            it = map.erase(it);
        } else {
            ++it;
        }
    }
}

uint64_t ordered_input_key(const io::Json& inputs, const PathResolver& paths) {
    auto hash = std::unique_ptr<XXH3_state_t, decltype(&XXH3_freeState)>(XXH3_createState(), &XXH3_freeState);
    if (!hash) {
        throw std::bad_alloc();
    }
    XXH3_64bits_reset(hash.get());
    for (const auto& input : inputs) {
        const auto path = paths.resolve(input.get<std::string>());
        const auto bytes = std::as_bytes(std::span(path.native()));
        XXH64_canonical_t length;
        XXH64_canonicalFromHash(&length, bytes.size());
        XXH3_64bits_update(hash.get(), &length, sizeof(length));
        XXH3_64bits_update(hash.get(), bytes.data(), bytes.size());
    }
    return XXH3_64bits_digest(hash.get());
}

// Hash decoded occupancy inputs. Multi-file formats can change even when the
// manifest and its timestamp are identical. Pins ONLY ColGeometry (0 bytes of ColColor/ColSH).
uint64_t geometry_hash(const splat::Splat& data) {
    constexpr size_t CHUNK_SIZE = 256;
    static_assert(splat::Splat::PAGE_ROWS % CHUNK_SIZE == 0);
    constexpr size_t CHUNKS_PER_PAGE = splat::Splat::PAGE_ROWS / CHUNK_SIZE;
    std::vector<uint64_t> chunks((data.size() + CHUNK_SIZE - 1) / CHUNK_SIZE);
    const uint64_t per_worker_bytes = static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * 44;
    storage::parallel_pages(data.page_count(), per_worker_bytes, [&](size_t page) {
        auto view = data.pin_read_chunk(page, splat::ColGeometry, storage::PinHint::Streaming);
        const auto x = view.x(), y = view.y(), z = view.z(), alpha = view.alpha();
        const auto sx = view.scale_x(), sy = view.scale_y(), sz = view.scale_z();
        const auto qx = view.quat_x(), qy = view.quat_y(), qz = view.quat_z(), qw = view.quat_w();
        const size_t rows = view.count();
        std::array<float, CHUNK_SIZE * 11> buffer;
        for (size_t local = 0; local < rows; local += CHUNK_SIZE) {
            const size_t count = std::min(CHUNK_SIZE, rows - local);
            float* out = buffer.data();
            for (size_t k = 0; k < count; ++k) {
                const size_t i = local + k;
                *out++ = x[i];
                *out++ = y[i];
                *out++ = z[i];
                *out++ = sx[i];
                *out++ = sy[i];
                *out++ = sz[i];
                *out++ = qx[i];
                *out++ = qy[i];
                *out++ = qz[i];
                *out++ = qw[i];
                *out++ = alpha[i];
            }
            chunks[page * CHUNKS_PER_PAGE + local / CHUNK_SIZE] =
                XXH3_64bits(buffer.data(), static_cast<size_t>(out - buffer.data()) * sizeof(float));
        }
    });
    return XXH3_64bits(chunks.data(), chunks.size() * sizeof(uint64_t));
}

bool same_voxel_paths(const io::Json& previous, const io::Json& current) {
    if (!previous.is_array() || previous.size() != current.size()) {
        return false;
    }
    ankerl::unordered_dense::set<std::string_view> remaining;
    remaining.reserve(current.size());
    for (const auto& path : current) {
        remaining.insert(path.get_ref<const std::string&>());
    }
    // Erasing matched paths also rejects duplicates in existing metadata.
    return std::ranges::all_of(previous, [&](const io::Json& path) {
        return path.is_string() && remaining.erase(path.get_ref<const std::string&>()) == 1;
    });
}

export class TaskContext {
public:
    explicit TaskContext(
        PathResolver resolver = PathResolver(), ComputeBackend default_backend = ComputeBackend::Gpu
    )
        : paths(std::move(resolver)), default_backend(default_backend) {}
    ~TaskContext() = default;
    const PathResolver paths;
    ComputeBackend default_backend = ComputeBackend::Gpu;

    const Resource& input(const io::Json& config) const {
        const auto& resource = this->resources_.at(config.at("input").get<std::string>()).data;
        if (const auto* data = std::get_if<SplatPtr>(&resource); data && *data) {
            (*data)->restore_default_tiers();
        }
        return resource;
    }

    const SplatPtr& splat_ptr(const io::Json& config) const {
        const auto& resource = this->input(config);
        if (const auto* data = std::get_if<SplatPtr>(&resource)) {
            return *data;
        }
        throw std::runtime_error("Task requires splat data");
    }

    splat::Splat take_splat(const io::Json& config) {
        const auto& pointer = this->splat_ptr(config);
        const auto name = config.at("input").get<std::string>();
        // Retained resources and aliases remain valid. A replaced/released sole owner
        // can transfer its paged TieredTable storage directly into the task.
        if (this->is_disposable(config, name) && pointer.use_count() == 1) {
            return std::move(*pointer);
        }
        return *pointer;
    }

    splat::Splat select_splat(const io::Json& config, std::span<const uint32_t> indices) {
        const auto& pointer = this->splat_ptr(config);
        const auto name = config.at("input").get<std::string>();
        if (this->is_disposable(config, name) && pointer.use_count() == 1) {
            return std::move(*pointer).select(indices);
        }
        return pointer->select(indices);
    }

    void set(const io::Json& config, Resource resource, bool inherit_grid = true) {
        size_t source;
        size_t lineage = this->parents_.size();
        size_t parent = NO_LINEAGE;
        if (config.contains("input")) {
            const auto& input = this->resources_.at(config.at("input").get<std::string>());
            source = input.source;
            if (inherit_grid) {
                parent = input.lineage;
                const auto* data = std::get_if<SplatPtr>(&resource);
                const auto* original = std::get_if<SplatPtr>(&input.data);
                if (data && original && *data == *original) {
                    lineage = parent;
                }
            }
        } else if (config.contains("inputs")) {
            const uint64_t key = ordered_input_key(config.at("inputs"), this->paths);
            const bool skip_hash =
                this->liveness_.active && (!this->liveness_.keep_voxel_cache ||
                                              (!this->read_sources_.contains(key) && !this->liveness_.has_future_read));
            const uint64_t signature = skip_hash ? 0 : geometry_hash(*std::get<SplatPtr>(resource));
            auto [entry, inserted] = this->read_sources_.try_emplace(
                key, ReadSource { this->next_source_, NO_LINEAGE, signature, !skip_hash }
            );
            if (inserted) {
                ++this->next_source_;
            }
            auto& read = entry->second;
            if (read.root_lineage_id == NO_LINEAGE ||
                (!skip_hash && (!read.has_hash || read.geometry_hash != signature))) {
                this->parents_.push_back(NO_LINEAGE);
                read.root_lineage_id = this->parents_.size() - 1;
                read.geometry_hash = signature;
                read.has_hash = !skip_hash;
            }
            source = read.source_id;
            lineage = read.root_lineage_id;
        } else {
            source = this->next_source_++;
        }
        if (lineage == this->parents_.size()) {
            this->parents_.push_back(parent);
        }
        const auto output = config.at("output").get<std::string>();
        this->written_.insert(output);
        this->resources_.insert_or_assign(output, Entry { std::move(resource), source, lineage });
    }

    void geometry_changed(const io::Json& config) {
        const auto* changed = this->splat_ptr(config).get();
        const auto lineage = this->parents_.size();
        this->parents_.push_back(NO_LINEAGE);
        for (auto& [key, entry] : this->resources_) {
            if (auto* point = std::get_if<SplatPtr>(&entry.data); point && point->get() == changed) {
                entry.lineage = lineage;
            }
        }
    }

    void begin_task(const io::Json& releases, TaskLivenessHint liveness = {}) {
        this->releases_.clear();
        this->written_.clear();
        for (const auto& name : releases) {
            this->releases_.insert(name.get<std::string>());
        }
        this->liveness_ = std::move(liveness);
    }

    void finish_task() {
        for (const auto& name : this->releases_) {
            if (!this->written_.contains(name)) {
                this->resources_.erase(name);
            }
        }
        this->releases_.clear();
        this->written_.clear();
        if (!this->liveness_.active) {
            return;
        }
        for (const auto& name : this->liveness_.auto_releases) {
            this->resources_.erase(name);
        }
        if (!this->liveness_.keep_voxel_cache) {
            this->voxel_cache_.clear();
        } else if (!this->liveness_.has_future_read) {
            ankerl::unordered_dense::set<size_t> live_sources;
            live_sources.reserve(this->resources_.size());
            for (const auto& [name, entry] : this->resources_) {
                live_sources.insert(entry.source);
            }
            erase_if_map(this->voxel_cache_, [&](const auto& pair) { return !live_sources.contains(pair.first); });
        }
        ankerl::unordered_dense::set<const splat::Splat*> next_step_splats;
        for (const auto& name : this->liveness_.next_step_uses) {
            const auto found = this->resources_.find(name);
            if (found == this->resources_.end()) {
                continue;
            }
            const auto& resource = found->second.data;
            if (const auto* ptr = std::get_if<SplatPtr>(&resource); ptr && *ptr) {
                next_step_splats.insert(ptr->get());
            } else if (const auto* files = std::get_if<std::vector<SingleFile>>(&resource)) {
                for (const auto& file : *files) {
                    if (const auto* fptr = std::get_if<SplatPtr>(&file.content); fptr && *fptr) {
                        next_step_splats.insert(fptr->get());
                    }
                }
            }
        }
        for (auto& [name, entry] : this->resources_) {
            if (this->liveness_.next_step_uses.contains(name)) {
                continue;
            }
            if (auto* ptr = std::get_if<SplatPtr>(&entry.data); ptr && *ptr) {
                if (!next_step_splats.contains(ptr->get())) {
                    (*ptr)->demote_to_archive();
                }
            } else if (auto* files = std::get_if<std::vector<SingleFile>>(&entry.data)) {
                for (auto& file : *files) {
                    if (auto* fptr = std::get_if<SplatPtr>(&file.content); fptr && *fptr) {
                        if (!next_step_splats.contains(fptr->get())) {
                            (*fptr)->demote_to_archive();
                        }
                    }
                }
            }
        }
        this->liveness_ = {};
    }

    void record_voxel(const io::Json& config) {
        const auto path = this->paths.resolve(config.at("output").get<std::string>()) / "voxel-meta.json";
        this->voxel_outputs_.insert_or_assign(path, this->resources_.at(config.at("input").get<std::string>()).source);
        this->update_lod_metadata();
    }

    void record_lod_metadata(const io::Json& config, const std::filesystem::path& path) {
        this->lod_outputs_.insert_or_assign(
            std::filesystem::absolute(path).lexically_normal(),
            this->resources_.at(config.at("input").get<std::string>()).source
        );
        this->update_lod_metadata();
    }

    const voxel::Occupancy* find_grid(const io::Json& config, voxel::GridSpec requested) const {
        const auto& input = this->resources_.at(config.at("input").get<std::string>());
        const auto source = this->voxel_cache_.find(input.source);
        if (source == this->voxel_cache_.end()) {
            return nullptr;
        }
        const voxel::Occupancy* best = nullptr;
        for (auto node = input.lineage; node != NO_LINEAGE; node = this->parents_[node]) {
            for (const auto& entry : source->second) {
                const auto& grid = entry->occupancy;
                if (entry->lineage != node || grid.spec.opacity_cutoff != requested.opacity_cutoff) {
                    continue;
                }
                if (grid.spec.voxel_resolution == requested.voxel_resolution) {
                    return &grid;
                }
                if (grid.spec.voxel_resolution < requested.voxel_resolution &&
                    (!best || grid.spec.voxel_resolution > best->spec.voxel_resolution)) {
                    best = &grid;
                }
            }
        }
        return best;
    }

    const voxel::Occupancy& store_grid(const io::Json& config, voxel::Occupancy&& grid) {
        const auto& input = this->resources_.at(config.at("input").get<std::string>());
        auto& cached_grids = this->voxel_cache_[input.source];
        for (const auto& entry : cached_grids) {
            if (entry->lineage == input.lineage && entry->occupancy.spec == grid.spec) {
                return entry->occupancy;
            }
        }
        const auto& entry = cached_grids.emplace_back(
            std::make_unique<CachedVoxelGrid>(CachedVoxelGrid { input.lineage, std::move(grid) })
        );
        return entry->occupancy;
    }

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

    bool is_disposable(const io::Json& config, const std::string& name) const {
        return config.value("output", "") == name || this->releases_.contains(name) ||
               (this->liveness_.active && this->liveness_.auto_releases.contains(name));
    }

    void update_lod_metadata() {
        // Output directories can be replaced by later Write tasks. Never keep links
        // to deleted files or update metadata belonging to a previous output.
        const auto missing = [](const auto& output) { return !std::filesystem::is_regular_file(output.first); };
        erase_if_map(this->voxel_outputs_, missing);
        erase_if_map(this->lod_outputs_, missing);
        for (const auto& [path, source] : this->lod_outputs_) {
            auto voxels = io::Json::array();
            for (const auto& [voxel, voxel_source] : this->voxel_outputs_) {
                if (voxel_source != source) {
                    continue;
                }
                const auto relative = voxel.lexically_relative(path.parent_path());
                if (relative.empty()) {
                    throw std::runtime_error("Voxel and LOD output must share a filesystem root for relative paths");
                }
                voxels.push_back(relative.generic_u8string());
            }
            auto meta = io::read_json(path);
            if (voxels.empty()) {
                if (!meta.erase("voxels")) {
                    continue;
                }
            } else {
                if (meta.contains("voxels") && same_voxel_paths(meta.at("voxels"), voxels)) {
                    continue;
                }
                meta["voxels"] = std::move(voxels);
            }
            const auto text = meta.dump();
            io::write_bytes(path, std::as_bytes(std::span(text)));
        }
    }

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

export class BaseTask {
public:
    virtual ~BaseTask() = default;
    virtual void exec(const io::Json& config, TaskContext& context) const = 0;
    virtual bool requires_gpu(const io::Json&, const TaskContext&) const { return false; }
};

float number(const io::Json& config, const char* key, float fallback) {
    return config.contains(key) && config.at(key).is_number() ? config.at(key).get<float>() : fallback;
}

export Eigen::Vector3f read_vector3(const io::Json& value) {
    std::array<float, 3> coordinates;
    if (value.is_object()) {
        coordinates = { value.at("x").get<float>(), value.at("y").get<float>(), value.at("z").get<float>() };
    } else {
        value.get_to(coordinates);
    }
    return Eigen::Map<const Eigen::Vector3f>(coordinates.data());
}

export ComputeBackend parse_backend_value(const io::Json& value, std::string_view prefix) {
    if (value.is_string()) {
        const auto& name = value.get_ref<const std::string&>();
        if (name == "cpu") {
            return ComputeBackend::Cpu;
        }
        if (name == "gpu") {
            return ComputeBackend::Gpu;
        }
    }
    throw std::runtime_error(std::string(prefix) + " backend must be cpu or gpu");
}

export ComputeBackend parse_compute_backend(
    const io::Json& config, ComputeBackend default_backend, std::string_view prefix
) {
    if (!config.contains("backend")) {
        return default_backend;
    }
    return parse_backend_value(config.at("backend"), prefix);
}

export void single_block(splat::Splat& data) {
    data.block_offsets = { 0 };
    data.block_counts = { data.size() };
    data.compute_bounding_box();
}

export void copy_partition_range(
    const splat::Splat& src, size_t src_offset, splat::Splat& dst, size_t dst_offset, size_t count, uint32_t mask
) {
    if (!count) {
        return;
    }
    const size_t src_sh = src.sh_count();
    const size_t dst_sh = dst.sh_count();
    if (mask == splat::ColSH && (src_sh == 0 || dst_sh == 0)) {
        return;
    }
    const size_t copy_sh = std::min(src_sh, dst_sh);
    size_t copied = 0;
    while (copied < count) {
        const size_t s_row = src_offset + copied;
        const size_t d_row = dst_offset + copied;
        const size_t s_page = s_row >> splat::Splat::PAGE_SHIFT;
        const size_t s_off = s_row & splat::Splat::PAGE_MASK;
        const size_t d_page = d_row >> splat::Splat::PAGE_SHIFT;
        const size_t d_off = d_row & splat::Splat::PAGE_MASK;
        const size_t step =
            std::min({ count - copied, splat::Splat::PAGE_ROWS - s_off, splat::Splat::PAGE_ROWS - d_off });
        const bool overwrite_all = (d_off == 0 && step == dst.page_row_count(d_page));
        auto s_view = src.pin_read_chunk(s_page, mask, storage::PinHint::Streaming);
        auto d_view = dst.pin_write_chunk(d_page, mask, overwrite_all, storage::PinHint::Streaming);
        if (mask == splat::ColHot) {
            std::copy_n(s_view.x().data() + s_off, step, d_view.x().data() + d_off);
            std::copy_n(s_view.y().data() + s_off, step, d_view.y().data() + d_off);
            std::copy_n(s_view.z().data() + s_off, step, d_view.z().data() + d_off);
            std::copy_n(s_view.alpha().data() + s_off, step, d_view.alpha().data() + d_off);
        } else if (mask == splat::ColShape) {
            std::copy_n(s_view.scale_x().data() + s_off, step, d_view.scale_x().data() + d_off);
            std::copy_n(s_view.scale_y().data() + s_off, step, d_view.scale_y().data() + d_off);
            std::copy_n(s_view.scale_z().data() + s_off, step, d_view.scale_z().data() + d_off);
            std::copy_n(s_view.quat_x().data() + s_off, step, d_view.quat_x().data() + d_off);
            std::copy_n(s_view.quat_y().data() + s_off, step, d_view.quat_y().data() + d_off);
            std::copy_n(s_view.quat_z().data() + s_off, step, d_view.quat_z().data() + d_off);
            std::copy_n(s_view.quat_w().data() + s_off, step, d_view.quat_w().data() + d_off);
        } else if (mask == splat::ColColor) {
            std::copy_n(s_view.red().data() + s_off, step, d_view.red().data() + d_off);
            std::copy_n(s_view.green().data() + s_off, step, d_view.green().data() + d_off);
            std::copy_n(s_view.blue().data() + s_off, step, d_view.blue().data() + d_off);
        } else if (mask == splat::ColSH) {
            if (src_sh == dst_sh) {
                std::copy_n(
                    s_view.sh_rest().data() + s_off * src_sh, step * src_sh, d_view.sh_rest().data() + d_off * dst_sh
                );
            } else {
                for (size_t i = 0; i < step; ++i) {
                    auto dst_row_span = d_view.sh_row(d_off + i);
                    std::copy_n(s_view.sh_row(s_off + i).data(), copy_sh, dst_row_span.data());
                    std::ranges::fill(dst_row_span.subspan(copy_sh), 0.0f);
                }
            }
        }
        copied += step;
    }
}

export template<typename Enum, size_t Count>
Enum parse_enum(const io::Json& value, const std::array<std::string_view, Count>& names, const char* message) {
    if (value.is_string()) {
        const auto found = std::ranges::find(names, utility::lower(value.get<std::string>()));
        if (found != names.end()) {
            return static_cast<Enum>(found - names.begin());
        }
    } else if (value.is_number_integer()) {
        const auto index = value.get<int64_t>();
        if (index >= 0 && static_cast<size_t>(index) < names.size()) {
            return static_cast<Enum>(index);
        }
    }
    throw std::runtime_error(message);
}

export size_t max_chunk_count(const io::Json& config) {
    if (!config.contains("maxChunkCounts")) {
        return 400000;
    }
    const auto& value = config.at("maxChunkCounts");
    if (!value.is_number()) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    if (value.is_number_unsigned()) {
        const auto count = value.get<uint64_t>();
        if (count == 0) {
            throw std::runtime_error("Invalid LOD configuration");
        }
        return static_cast<size_t>(count);
    }
    const double raw = value.get<double>();
    if (!std::isfinite(raw) || raw <= 0.0) {
        throw std::runtime_error("Invalid LOD configuration");
    }
    return value.get<size_t>();
}

export splat::block::SplitNormal split_normal(const io::Json& config) {
    if (!config.contains("splitNormal")) {
        return splat::block::SplitNormal::None;
    }
    constexpr std::array<std::string_view, 4> NAMES { "none", "x", "y", "z" };
    return parse_enum<splat::block::SplitNormal>(config.at("splitNormal"), NAMES, "Invalid splitNormal");
}

export splat::lod::BackendType lod_backend(
    const io::Json& config, ComputeBackend default_backend = ComputeBackend::Gpu
) {
    return parse_compute_backend(config, default_backend, "LOD");
}

export size_t target_count(const splat::Splat& data, const io::Json& config, float ratio, float count) {
    ratio = number(config, "ratio", ratio);
    count = number(config, "counts", count);
    const auto target = std::min(std::ceil(data.size() * ratio), count);
    if (!std::isfinite(target) || target < 0 || target > data.size()) {
        throw std::runtime_error("Invalid LOD target count");
    }
    utility::logger().info(
        "expected -> ", static_cast<size_t>(target), '(', utility::fixed(target / data.size() * 100),
        "%) | ratio=", ratio, " counts=", utility::fixed(count, 0)
    );
    return static_cast<size_t>(target);
}
} // namespace splat_transform::pipeline
