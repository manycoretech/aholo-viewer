export module splat_transform.pipeline.tasks_io;

import std;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io;
import splat_transform.pipeline.context;

namespace splat_transform::pipeline {
using io::Json;

io::FileOptions file_options(const Json& config) {
    io::FileOptions options;
    options.version = config.value("version", options.version);
    options.compress_level = config.value("compressLevel", options.compress_level);
    options.palette_size = config.value("paletteSize", options.palette_size);
    options.color_error = config.value("colorError", options.color_error);
    options.high_precision = config.value("highPrecision", options.high_precision);
    options.enable_morton_sort = config.value("enableMortonSort", options.enable_morton_sort);
    if (const auto bits = config.find("shBits"); bits != config.end() && bits->size() == 3) {
        std::ranges::copy(bits->get<std::array<uint32_t, 3>>(), options.sh_bits.begin());
    } else {
        options.sh_bits = config.value("shBits", io::FileOptions::default_sh_bits);
    }
    return options;
}

uint64_t estimate_write_working_bytes(const splat::Splat& data, const io::IFile& format) noexcept {
    const uint32_t degree = std::min(data.sh_degree, format.max_sh_degree());
    const uint64_t pin_bytes = io::splat_pin_bytes(data, splat::ColBase | (degree > 0 ? splat::ColSH : 0));
    const uint64_t rows = static_cast<uint64_t>(data.size());
    const uint64_t extra = format.prepin_extra_bytes(data.size(), degree);
    const uint64_t extra_headroom = extra > (64ULL << 20) ? extra : (16ULL << 20);
    return std::max<uint64_t>(24ULL << 20, pin_bytes + rows * 8ULL + extra_headroom);
}

uint64_t compute_usable_write_limit(
    const std::shared_ptr<storage::TieredCache>& cache, uint64_t active_write_bytes
) noexcept {
    if (!cache || cache->budget().is_unlimited()) {
        return std::numeric_limits<uint64_t>::max();
    }
    const uint64_t limit = cache->budget().limit_bytes();
    // Match TieredCache's 75% prepin pool so admitted workers never contend on try_claim_prepin.
    const uint64_t usable = (limit / 4) * 3 + ((limit % 4) * 3) / 4;
    const uint64_t total_reserved = cache->budget().reserved_bytes();
    const uint64_t other_reserved = total_reserved > active_write_bytes ? (total_reserved - active_write_bytes) : 0;
    return usable > other_reserved ? (usable - other_reserved) : 0;
}

struct WriteAdmissionGate {
    std::mutex mutex;
    std::condition_variable cv;
    size_t active = 0;
    uint64_t active_bytes = 0;
    std::atomic<bool> failed { false };
    std::exception_ptr first_error;
};

struct AdmittedWriteLease {
    WriteAdmissionGate* gate = nullptr;
    uint64_t bytes = 0;

    AdmittedWriteLease() noexcept = default;
    AdmittedWriteLease(WriteAdmissionGate& admission_gate, uint64_t reserved_bytes) noexcept
        : gate(&admission_gate), bytes(reserved_bytes) {}
    AdmittedWriteLease(const AdmittedWriteLease&) = delete;
    AdmittedWriteLease& operator=(const AdmittedWriteLease&) = delete;
    AdmittedWriteLease(AdmittedWriteLease&& other) noexcept
        : gate(std::exchange(other.gate, nullptr)), bytes(std::exchange(other.bytes, 0)) {}
    AdmittedWriteLease& operator=(AdmittedWriteLease&& other) noexcept {
        if (this != &other) {
            this->release();
            this->gate = std::exchange(other.gate, nullptr);
            this->bytes = std::exchange(other.bytes, 0);
        }
        return *this;
    }
    ~AdmittedWriteLease() noexcept { this->release(); }

    void release() noexcept {
        if (!this->gate) {
            return;
        }
        auto* g = std::exchange(this->gate, nullptr);
        const uint64_t b = std::exchange(this->bytes, 0);
        {
            std::lock_guard lock(g->mutex);
            if (g->active > 0) {
                --g->active;
            }
            g->active_bytes = g->active_bytes > b ? (g->active_bytes - b) : 0;
        }
        g->cv.notify_all();
    }
};

struct SplatWrite {
    std::filesystem::path path;
    SplatPtr data;
    io::FileOptions options;
    uint64_t working_bytes = 0;
    void operator()() const {
        io::write_splat(this->path, *this->data, this->options);
        this->data->demote_to_archive();
        storage::TieredCache::evict_current_if_over_budget();
    }
};

void write_resource(
    const Resource& resource, const std::filesystem::path& path, const io::FileOptions& options,
    const PathResolver& paths, size_t parallel_limit
) {
    const auto output = path.string();
    auto& logger = utility::logger();
    if (const auto* data = std::get_if<SplatPtr>(&resource)) {
        logger.info("writing splat -> file=\"", output, "\" count=", (*data)->size(), " SH=", (*data)->sh_degree);
        io::write_splat(path, **data, options);
        logger.info("writing done");
        return;
    }
    if (std::filesystem::exists(path)) {
        const auto directory = std::filesystem::canonical(path);
        if (directory == directory.root_path() || std::filesystem::equivalent(directory, paths.work_dir()) ||
            std::filesystem::equivalent(directory, paths.pipeline_dir())) {
            throw std::runtime_error("Refusing to replace the root, working directory, or pipeline directory");
        }
        std::filesystem::remove_all(path);
        logger.info("exist dir ", output, ", removed");
    }
    std::filesystem::create_directories(path);
    const auto& files = std::get<std::vector<SingleFile>>(resource);
    auto& pool = utility::threading::default_pool();
    const size_t max_workers = std::max<size_t>(1, std::min(pool.thread_count(), parallel_limit));
    auto cache = storage::TieredCache::current();
    const bool unlimited = !cache || cache->budget().is_unlimited();
    logger.info("writing bundle -> dir=\"", output, "\" files=", files.size());
    bool sh_truncated = false;
    {
        auto quiet = logger.silence();
        std::vector<SplatWrite> cpu_files;
        std::vector<SplatWrite> gpu_files;
        cpu_files.reserve(files.size());
        std::mutex progress_mutex;
        size_t index = 0;
        auto progress = [&](const std::filesystem::path& file) {
            std::lock_guard lock(progress_mutex);
            logger.progress("- ", file.lexically_normal().string(), " (", ++index, '/', files.size(), ')');
        };
        for (const auto& file : files) {
            const auto destination = path / io::utf8_path(file.name);
            if (const auto* text = std::get_if<std::string>(&file.content)) {
                progress(destination);
                io::write_bytes(destination, std::as_bytes(std::span(*text)));
                continue;
            }
            const auto format = io::create_file(destination.extension().string(), options, io::FileOperation::Write);
            const auto& splat_ptr = std::get<SplatPtr>(file.content);
            SplatWrite write {
                destination,
                splat_ptr,
                options,
                estimate_write_working_bytes(*splat_ptr, *format),
            };
            sh_truncated |= write.data->sh_degree > format->max_sh_degree();
            if (file.preserve_order || format->preserve_bundle_order()) {
                write.options.enable_morton_sort = false;
            }
            if (format->requires_gpu()) {
                gpu_files.push_back(std::move(write));
            } else {
                cpu_files.push_back(std::move(write));
            }
        }

        // Largest-Processing-Time-First order so giant merged chunks start at t = 0
        // instead of blocking behind smaller files or serializing the tail.
        std::ranges::stable_sort(cpu_files, [](const SplatWrite& lhs, const SplatWrite& rhs) {
            return lhs.data->size() > rhs.data->size();
        });

        if (!cpu_files.empty()) {
            if (max_workers <= 1 || pool.owns_current_thread()) {
                for (const auto& write : cpu_files) {
                    progress(write.path);
                    write();
                }
            } else {
                // Coordinator-driven admission on the calling thread so pool workers never block
                // on gate.cv.wait() (preventing LIFO work-helping self-deadlock and keeping idle
                // pool threads free for intra-file Morton sort / permutation / compression).
                WriteAdmissionGate gate;
                utility::threading::TaskGroup<void> workers(pool, cpu_files.size());
                const uint64_t usable_cap =
                    unlimited ? 0
                              : ((cache->budget().limit_bytes() / 4) * 3 + ((cache->budget().limit_bytes() % 4) * 3) / 4);
                for (size_t file_idx = 0; file_idx < cpu_files.size(); ++file_idx) {
                    const uint64_t working_bytes = cpu_files[file_idx].working_bytes;
                    uint64_t reserve_bytes = 0;
                    {
                        std::unique_lock lock(gate.mutex);
                        gate.cv.wait(lock, [&] {
                            if (gate.failed.load(std::memory_order_acquire)) {
                                return true;
                            }
                            if (gate.active >= max_workers) {
                                return false;
                            }
                            // 1-solo-worker progress guarantee so a single huge chunk always proceeds.
                            if (unlimited || gate.active == 0) {
                                return true;
                            }
                            const uint64_t usable = compute_usable_write_limit(cache, gate.active_bytes);
                            return gate.active_bytes + working_bytes <= usable;
                        });
                        if (gate.failed.load(std::memory_order_acquire)) {
                            break;
                        }
                        if (!unlimited) {
                            reserve_bytes = gate.active == 0 ? std::min(working_bytes, usable_cap) : working_bytes;
                        }
                        ++gate.active;
                        gate.active_bytes += reserve_bytes;
                    }

                    AdmittedWriteLease lease(gate, reserve_bytes);
                    workers.submit(
                        [&, file_idx](AdmittedWriteLease admitted) {
                            (void)admitted;
                            if (gate.failed.load(std::memory_order_acquire)) {
                                return;
                            }
                            try {
                                progress(cpu_files[file_idx].path);
                                cpu_files[file_idx]();
                            } catch (...) {
                                {
                                    std::lock_guard lock(gate.mutex);
                                    if (!gate.first_error) {
                                        gate.first_error = std::current_exception();
                                    }
                                    gate.failed.store(true, std::memory_order_release);
                                }
                                gate.cv.notify_all();
                            }
                        },
                        std::move(lease)
                    );
                }
                for (size_t w = 0; w < workers.size(); ++w) {
                    workers.get(w);
                }
                if (gate.first_error) {
                    std::rethrow_exception(gate.first_error);
                }
            }
        }

        for (const auto& write : gpu_files) {
            progress(write.path);
            write();
        }
    }
    if (sh_truncated) {
        logger.warn("SH degree truncated in bundle output.");
    }
    logger.info("writing bundle done -> dir=\"", output, "\" files=", files.size());
}

export class ReadTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        std::vector<splat::Splat> parts;
        const auto& inputs = config.at("inputs");
        parts.reserve(inputs.size());
        const auto max_sh = config.value("maxShDegree", splat::MAX_SH_DEGREE);
        std::uintmax_t total_bytes = 0;
        for (const auto& input : inputs) {
            const auto path = context.paths.resolve(input.get<std::string>());
            total_bytes += std::filesystem::file_size(path);
            auto part = io::read_splat(path, max_sh);
            if (inputs.size() > 1) {
                part.demote_to_archive();
            }
            parts.push_back(std::move(part));
        }
        auto data = std::make_shared<splat::Splat>(
            parts.size() == 1 ? std::move(parts.front()) : splat::combine(std::move(parts), true)
        );
        data->restore_default_tiers();
        auto& logger = utility::logger();
        logger.info(
            "load: ", inputs.size(), " files | sizes=", utility::fixed(static_cast<float>(total_bytes) / (1024 * 1024)),
            "MB"
        );
        for (const auto& input : inputs) {
            logger.info("  - ", context.paths.resolve(input.get<std::string>()).string());
        }
        logger.info("counts: ", data->size(), ", SH: ", data->sh_degree);
        context.set(config, std::move(data));
        logger.info("stored -> \"", config.at("output").get<std::string>(), '"');
    }
};

export class WriteTask final : public BaseTask {
public:
    void exec(const io::Json& config, TaskContext& context) const override {
        const auto& resource = context.input(config);
        const auto output = context.paths.resolve(config.at("output").get<std::string>());
        size_t parallel_limit = utility::threading::default_pool().thread_count();
        if (config.contains("parallelCounts") && config.at("parallelCounts").is_number_integer()) {
            const auto requested = config.at("parallelCounts").get<int64_t>();
            if (requested > 0) {
                parallel_limit = static_cast<size_t>(requested);
            }
        }
        write_resource(resource, output, file_options(config), context.paths, parallel_limit);
        if (const auto* files = std::get_if<std::vector<SingleFile>>(&resource)) {
            for (const auto& file : *files) {
                if (file.name == "lod-meta.json" && std::holds_alternative<std::string>(file.content)) {
                    context.record_lod_metadata(config, output / file.name);
                }
            }
        }
    }

    bool requires_gpu(const io::Json& config, const TaskContext& context) const override {
        const auto& resource = context.input(config);
        if (std::holds_alternative<SplatPtr>(resource)) {
            return io::create_file(
                context.paths.resolve(config.at("output").get<std::string>()).extension().string(), {},
                io::FileOperation::Write
            )
                ->requires_gpu();
        }
        for (const auto& file : std::get<std::vector<SingleFile>>(resource)) {
            if (std::holds_alternative<SplatPtr>(file.content) &&
                io::create_file(io::utf8_path(file.name).extension().string(), {}, io::FileOperation::Write)
                    ->requires_gpu()) {
                return true;
            }
        }
        return false;
    }
};
} // namespace splat_transform::pipeline
