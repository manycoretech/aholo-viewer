export module splat_transform.pipeline.runner;

import std;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu;
import splat_transform.io;
import splat_transform.pipeline.context;
import splat_transform.pipeline.modify;
import splat_transform.pipeline.tasks_io;
import splat_transform.pipeline.tasks_data;
import splat_transform.pipeline.tasks_lod;
import splat_transform.pipeline.skeleton_lod;

namespace splat_transform::pipeline {
struct TaskType {
    std::string_view name;
    std::unique_ptr<BaseTask> (*create)();
};
template<typename T>
std::unique_ptr<BaseTask> make_task() {
    return std::make_unique<T>();
}
inline constexpr std::array TASKS {
    TaskType { "Read", make_task<ReadTask> },
    TaskType { "Write", make_task<WriteTask> },
    TaskType { "Modify", make_task<ModifyTask> },
    TaskType { "Filter", make_task<FilterTask> },
    TaskType { "Select", make_task<SelectTask> },
    TaskType { "ReplaceAppend", make_task<ReplaceAppendTask> },
    TaskType { "ExtractLodLevel", make_task<ExtractLodLevelTask> },
    TaskType { "SkeletonLod", make_task<SkeletonLodTask> },
    TaskType { "FlexLod", make_task<FlexLodTask> },
    TaskType { "AutoLod", make_task<AutoLodTask> },
    TaskType { "AutoChunkLod", make_task<AutoChunkLodTask> },
    TaskType { "Split", make_task<SplitTask> },
    TaskType { "SplitSplatTask", make_task<SplitTask> }, // Legacy version 1 alias.
    TaskType { "Voxel", make_task<VoxelTask> },
};

struct ResolvedMemoryLimit {
    uint64_t bytes = 0;
    bool is_explicit = false;
};

bool has_non_whitespace(std::string_view text) noexcept {
    return std::ranges::any_of(text, [](unsigned char ch) { return !std::isspace(ch); });
}

ResolvedMemoryLimit resolve_memory_limit(
    const io::Json& pipeline, const storage::SystemMemoryInfo& mem_info
) {
    if (pipeline.contains("memoryLimit") && !pipeline.at("memoryLimit").is_null()) {
        const auto& value = pipeline.at("memoryLimit");
        if (value.is_string()) {
            const auto spec = value.get<std::string>();
            return { storage::parse_memory_limit_spec(spec, mem_info), has_non_whitespace(spec) };
        }
        if (value.is_number_integer()) {
            if (value.is_number_unsigned()) {
                return { value.get<uint64_t>(), true };
            }
            const auto signed_bytes = value.get<int64_t>();
            if (signed_bytes < 0) {
                throw std::invalid_argument("memoryLimit must be non-negative (0 for unlimited)");
            }
            return { static_cast<uint64_t>(signed_bytes), true };
        }
        throw std::invalid_argument(
            "memoryLimit must be a non-negative integer byte count (0 for unlimited) or size string"
        );
    }
    return { storage::parse_memory_limit_spec("", mem_info), false };
}

ComputeBackend resolve_pipeline_backend(const io::Json& pipeline) {
    if (!pipeline.contains("backend") || pipeline.at("backend").is_null()) {
        return ComputeBackend::Gpu;
    }
    return parse_backend_value(pipeline.at("backend"), "Pipeline");
}

std::filesystem::path resolve_cache_dir(
    const io::Json& pipeline, const PathResolver& paths
) {
    if (pipeline.contains("cacheDir") && !pipeline.at("cacheDir").is_null()) {
        const auto& value = pipeline.at("cacheDir");
        if (!value.is_string()) {
            throw std::invalid_argument("cacheDir must be a string path");
        }
        const auto raw = value.get<std::string>();
        if (!raw.empty()) {
            return paths.resolve(raw);
        }
    }
    return {};
}

bool is_resource_writer(std::string_view type) noexcept {
    return type != "Write" && type != "Voxel";
}

bool is_voxel_filter_task(std::string_view type, const io::Json& config) {
    if (type != "Filter") {
        return false;
    }
    if (!config.contains("mode")) {
        return true;
    }
    const auto& mode = config.at("mode");
    if (mode.is_string()) {
        const auto name = utility::lower(mode.get<std::string>());
        return name != "box" && name != "sphere";
    }
    if (mode.is_number_integer()) {
        const auto idx = mode.get<int64_t>();
        return idx != 0 && idx != 1;
    }
    return true;
}

struct TaskIo {
    std::vector<std::string> reads;
    std::optional<std::string> write;
    bool is_read_task = false;
    bool is_voxel_filter = false;
};

std::vector<TaskLivenessHint> analyze_liveness(const io::Json& task_specs) {
    const size_t n = task_specs.size();
    std::vector<TaskIo> io_info(n);
    for (auto&& [spec, info] : std::views::zip(task_specs, io_info)) {
        const auto type = spec.at("type").get<std::string>();
        const auto config = spec.value("config", io::Json::object());
        info.is_read_task = (type == "Read");
        info.is_voxel_filter = is_voxel_filter_task(type, config);
        if (config.is_object()) {
            if (const auto it = config.find("input"); it != config.end() && it->is_string()) {
                info.reads.push_back(it->get<std::string>());
            }
            if (const auto it = config.find("patch"); it != config.end() && it->is_string()) {
                info.reads.push_back(it->get<std::string>());
            }
            if (is_resource_writer(type)) {
                if (const auto it = config.find("output"); it != config.end() && it->is_string()) {
                    info.write = it->get<std::string>();
                }
            }
        }
    }

    std::vector<TaskLivenessHint> hints(n);
    ankerl::unordered_dense::set<std::string> live_reads;
    bool future_voxel_filter = false;
    bool future_read = false;
    for (size_t i = n; i-- > 0;) {
        auto& hint = hints[i];
        hint.active = true;
        hint.keep_voxel_cache = future_voxel_filter;
        hint.has_future_read = future_read;
        if (i + 1 < n) {
            for (const auto& name : io_info[i + 1].reads) {
                hint.next_step_uses.insert(name);
            }
        }
        for (const auto& name : io_info[i].reads) {
            if (!live_reads.contains(name)) {
                hint.auto_releases.insert(name);
            }
        }
        if (io_info[i].write.has_value()) {
            if (!live_reads.contains(*io_info[i].write)) {
                hint.auto_releases.insert(*io_info[i].write);
            }
            live_reads.erase(*io_info[i].write);
        }
        for (const auto& name : io_info[i].reads) {
            live_reads.insert(name);
        }
        future_voxel_filter |= io_info[i].is_voxel_filter;
        future_read |= io_info[i].is_read_task;
    }
    return hints;
}

export std::unique_ptr<BaseTask> create_task(std::string_view type) {
    const auto found = std::ranges::find(TASKS, type, &TaskType::name);
    if (found == TASKS.end()) {
        throw std::runtime_error("Unknown pipeline task: " + std::string(type));
    }
    return found->create();
}

export void run(const io::Json& pipeline, const std::filesystem::path& pipeline_file = {}) {
    if (!pipeline.contains("tasks") || !pipeline.at("tasks").is_array()) {
        throw std::runtime_error("Expected a pipeline with a tasks array");
    }
    const ComputeBackend default_backend = resolve_pipeline_backend(pipeline);
    PathResolver paths(pipeline, pipeline_file);
    if (pipeline.contains("cpuWorkers")) {
        const auto& workers = pipeline.at("cpuWorkers");
        if (!workers.is_number_integer() ||
            (workers.is_number_unsigned() ? workers.get<uint64_t>() == 0 : workers.get<int64_t>() <= 0)) {
            throw std::runtime_error("cpuWorkers must be a positive integer");
        }
        utility::threading::configure_default_pool(workers.get<size_t>());
    } else {
        utility::threading::configure_default_pool(0);
    }
    const auto mem_info = storage::query_system_memory();
    const auto memory_limit = resolve_memory_limit(pipeline, mem_info);
    const std::filesystem::path cache_dir = resolve_cache_dir(pipeline, paths);

    // Declare ScopedCacheScope BEFORE gpu::DeviceGuard and TaskContext so reverse destruction
    // releases all Splat/TieredTable pages before ScratchStore closes handles and deletes cache_dir.
    storage::ScopedCacheScope cache_scope(
        storage::TieredCacheConfig {
            .memory_limit_bytes = memory_limit.bytes,
            .cache_dir = cache_dir,
        }
    );

    // Destroy all tasks and their resources before the owning GPU scope.
    gpu::DeviceGuard device_guard;
    const auto gpu_index = pipeline.value("gpu", static_cast<uint32_t>(0));
    gpu::select_device(gpu_index);
    const auto& task_specs = pipeline.at("tasks");
    std::vector<std::unique_ptr<BaseTask>> tasks;
    tasks.reserve(task_specs.size());
    for (const auto& task : task_specs) {
        tasks.push_back(create_task(task.at("type").get<std::string>()));
    }
    auto liveness_hints = analyze_liveness(task_specs);

    auto& logger = utility::logger();
    auto pipeline_log = logger.scope("");
    auto total_time = logger.time("Total elapsed time");
    {
        auto cpu_log = logger.scope("[Task:CPU]");
        logger.info("CPU workers: ", utility::threading::default_thread_count());
    }
    {
        auto mem_log = logger.scope("[Task:Memory]");
        if (memory_limit.bytes == 0) {
            logger.info(
                "Memory budget: unlimited (in-memory only, available: ",
                utility::format_size(static_cast<size_t>(mem_info.available_physical_bytes)),
                ", total: ", utility::format_size(static_cast<size_t>(mem_info.total_physical_bytes)), ')'
            );
        } else {
            logger.info(
                "Memory budget: ", utility::format_size(static_cast<size_t>(memory_limit.bytes)),
                " (available: ", utility::format_size(static_cast<size_t>(mem_info.available_physical_bytes)),
                ", total: ", utility::format_size(static_cast<size_t>(mem_info.total_physical_bytes)), ')'
            );
            if (memory_limit.is_explicit && mem_info.available_physical_bytes > 0 &&
                static_cast<double>(memory_limit.bytes) >
                    static_cast<double>(mem_info.available_physical_bytes) * 0.95) {
                logger.warn(
                    "Configured memoryLimit (", utility::format_size(static_cast<size_t>(memory_limit.bytes)),
                    ") exceeds 95% of currently available physical RAM (",
                    utility::format_size(static_cast<size_t>(mem_info.available_physical_bytes)),
                    ") and may cause OS paging."
                );
            }
        }
    }
    TaskContext context(std::move(paths), default_backend);
    bool gpu_selected = false;
    for (auto&& [spec, task, hint] : std::views::zip(task_specs, tasks, liveness_hints)) {
        const auto config = spec.value("config", io::Json::object());
        context.begin_task(spec.value("release", io::Json::array()), std::move(hint));
        if (!gpu_selected && task->requires_gpu(config, context)) {
            auto gpu_log = logger.scope("[Task:GPU]");
            logger.info("Any task requires GPU detected, initialize GPU adapter: ", gpu_index, ".");
            gpu_selected = true;
        }
        auto task_log = logger.scope("[Task:" + spec.at("type").get<std::string>() + '#' + spec.value("id", "") + ']');
        auto elapsed = logger.time("elapsed time");
        task->exec(config, context);
        context.finish_task();
    }
}
} // namespace splat_transform::pipeline
