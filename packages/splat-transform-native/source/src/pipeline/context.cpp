#include <pipeline/context.h>
#include <spatial/features.h>
#include <storage/tiered_cache.h>
#include <xxhash.h>
#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string_view>

namespace splat_transform::pipeline {
namespace {
constexpr size_t NO_LINEAGE = std::numeric_limits<size_t>::max();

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
    constexpr size_t chunk_size = 256;
    static_assert(splat::Splat::PAGE_ROWS % chunk_size == 0);
    constexpr size_t chunks_per_page = splat::Splat::PAGE_ROWS / chunk_size;
    std::vector<uint64_t> chunks((data.size() + chunk_size - 1) / chunk_size);
    const uint64_t per_worker_bytes = static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * 44;
    splat_transform::detail::parallel_pages(data.page_count(), per_worker_bytes, [&](size_t page) {
        auto view = data.pin_read_chunk(page, splat::ColGeometry, storage::PinHint::Streaming);
        const auto x = view.x(), y = view.y(), z = view.z(), alpha = view.alpha();
        const auto sx = view.scale_x(), sy = view.scale_y(), sz = view.scale_z();
        const auto qx = view.quat_x(), qy = view.quat_y(), qz = view.quat_z(), qw = view.quat_w();
        const size_t rows = view.count();
        std::array<float, chunk_size * 11> buffer;
        for (size_t local = 0; local < rows; local += chunk_size) {
            const size_t count = std::min(chunk_size, rows - local);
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
            chunks[page * chunks_per_page + local / chunk_size] =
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
} // namespace
TaskContext::TaskContext(PathResolver resolver, ComputeBackend default_backend)
    : paths(std::move(resolver)), default_backend(default_backend) {}
TaskContext::~TaskContext() = default;
const Resource& TaskContext::input(const io::Json& config) const {
    const auto& resource = this->resources_.at(config.at("input").get<std::string>()).data;
    if (const auto* data = std::get_if<SplatPtr>(&resource); data && *data) {
        (*data)->restore_default_tiers();
    }
    return resource;
}
const SplatPtr& TaskContext::splat_ptr(const io::Json& config) const {
    const auto& resource = this->input(config);
    if (const auto* data = std::get_if<SplatPtr>(&resource)) {
        return *data;
    }
    throw std::runtime_error("Task requires splat data");
}
bool TaskContext::is_disposable(const io::Json& config, const std::string& name) const {
    return config.value("output", "") == name || this->releases_.contains(name) ||
           (this->liveness_.active && this->liveness_.auto_releases.contains(name));
}
splat::Splat TaskContext::take_splat(const io::Json& config) {
    const auto& pointer = this->splat_ptr(config);
    const auto name = config.at("input").get<std::string>();
    // Retained resources and aliases remain valid. A replaced/released sole owner
    // can transfer its paged TieredTable storage directly into the task.
    if (this->is_disposable(config, name) && pointer.use_count() == 1) {
        return std::move(*pointer);
    }
    return *pointer;
}
splat::Splat TaskContext::select_splat(const io::Json& config, std::span<const uint32_t> indices) {
    const auto& pointer = this->splat_ptr(config);
    const auto name = config.at("input").get<std::string>();
    if (this->is_disposable(config, name) && pointer.use_count() == 1) {
        return std::move(*pointer).select(indices);
    }
    return pointer->select(indices);
}
void TaskContext::geometry_changed(const io::Json& config) {
    const auto* changed = this->splat_ptr(config).get();
    const auto lineage = this->parents_.size();
    this->parents_.push_back(NO_LINEAGE);
    for (auto& [key, entry] : this->resources_) {
        if (auto* point = std::get_if<SplatPtr>(&entry.data); point && point->get() == changed) {
            entry.lineage = lineage;
        }
    }
}
void TaskContext::set(const io::Json& config, Resource resource, bool inherit_grid) {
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
            this->liveness_.active &&
            (!this->liveness_.keep_voxel_cache ||
                (!this->read_sources_.contains(key) && !this->liveness_.has_future_read));
        const uint64_t signature = skip_hash ? 0 : geometry_hash(*std::get<SplatPtr>(resource));
        auto [entry, inserted] = this->read_sources_.try_emplace(
            key, ReadSource { this->next_source_, NO_LINEAGE, signature, !skip_hash }
        );
        if (inserted) {
            ++this->next_source_;
        }
        auto& read = entry->second;
        if (read.root_lineage_id == NO_LINEAGE || (!skip_hash && (!read.has_hash || read.geometry_hash != signature))) {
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
const voxel::Occupancy* TaskContext::find_grid(const io::Json& config, voxel::GridSpec requested) const {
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
const voxel::Occupancy& TaskContext::store_grid(const io::Json& config, voxel::Occupancy&& grid) {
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
void TaskContext::begin_task(const io::Json& releases, TaskLivenessHint liveness) {
    this->releases_.clear();
    this->written_.clear();
    for (const auto& name : releases) {
        this->releases_.insert(name.get<std::string>());
    }
    this->liveness_ = std::move(liveness);
}
void TaskContext::finish_task() {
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
void TaskContext::record_voxel(const io::Json& config) {
    const auto path = this->paths.resolve(config.at("output").get<std::string>()) / "voxel-meta.json";
    this->voxel_outputs_.insert_or_assign(path, this->resources_.at(config.at("input").get<std::string>()).source);
    this->update_lod_metadata();
}
void TaskContext::record_lod_metadata(const io::Json& config, const std::filesystem::path& path) {
    this->lod_outputs_.insert_or_assign(
        std::filesystem::absolute(path).lexically_normal(),
        this->resources_.at(config.at("input").get<std::string>()).source
    );
    this->update_lod_metadata();
}
void TaskContext::update_lod_metadata() {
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
} // namespace splat_transform::pipeline
