module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#undef ERROR
#undef DELETE
#undef interface
#undef near
#undef far
#undef small
#elif defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

export module splat_transform.utility.thread_pool;

import std;
import splat_transform.utility.core;

export namespace splat_transform::utility::platform_limits {

#if defined(_WIN32)

bool query_current_job_object_bytes(uint32_t info_class, void* out, size_t size) noexcept {
    BOOL in_job = FALSE;
    if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) || !in_job) {
        return false;
    }
    DWORD returned_len = 0;
    return QueryInformationJobObject(
               nullptr, static_cast<JOBOBJECTINFOCLASS>(info_class), out, static_cast<DWORD>(size), &returned_len
           ) != 0;
}

template<typename T>
bool query_current_job_object_info(uint32_t info_class, T& out) noexcept {
    return query_current_job_object_bytes(info_class, &out, sizeof(T));
}

#elif defined(__linux__)

struct CgroupPaths {
    std::string v2_rel;
    std::string v1_rel;
    bool has_v2 = false;
    bool has_v1 = false;
};

CgroupPaths parse_proc_self_cgroup(std::string_view v1_controller) {
    CgroupPaths result;
    std::ifstream cgroup_file("/proc/self/cgroup");
    std::string line;
    while (std::getline(cgroup_file, line)) {
        const size_t first_colon = line.find(':');
        if (first_colon == std::string::npos) {
            continue;
        }
        const size_t second_colon = line.find(':', first_colon + 1);
        if (second_colon == std::string::npos) {
            continue;
        }
        const std::string_view controllers(line.data() + first_colon + 1, second_colon - first_colon - 1);
        const std::string path = line.substr(second_colon + 1);
        if (controllers.empty()) {
            result.v2_rel = path;
            result.has_v2 = true;
            continue;
        }
        if (std::ranges::any_of(controllers | std::views::split(','), [&](auto sub) {
                return std::string_view(sub) == v1_controller;
            })) {
            result.v1_rel = path;
            result.has_v1 = true;
        }
    }
    return result;
}

std::filesystem::path join_cgroup_subpath(const std::filesystem::path& root, std::string_view rel_path) {
    while (!rel_path.empty() && rel_path.front() == '/') {
        rel_path.remove_prefix(1);
    }
    while (!rel_path.empty() && (rel_path.back() == '\r' || rel_path.back() == '\n')) {
        rel_path.remove_suffix(1);
    }
    if (rel_path.empty()) {
        return root;
    }
    return root / std::filesystem::path(rel_path);
}

template<std::integral T>
bool parse_integer_token(std::string_view token, T& out) noexcept {
    if (token.empty()) {
        return false;
    }
    T value {};
    const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), value);
    if (ec != std::errc {} || ptr != token.data() + token.size()) {
        return false;
    }
    out = value;
    return true;
}

template<std::integral T>
bool read_first_integer_file(const std::filesystem::path& path, T& out) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    std::string token;
    if (!(file >> token)) {
        return false;
    }
    return parse_integer_token(token, out);
}

template<std::invocable<const std::filesystem::path&> Fn>
void walk_cgroup_hierarchy(const std::filesystem::path& root, std::string_view rel_path, Fn&& visitor) {
    std::filesystem::path dir = join_cgroup_subpath(root, rel_path);
    while (true) {
        visitor(dir);
        if (dir == root || !dir.has_parent_path() || dir.parent_path() == dir) {
            break;
        }
        dir = dir.parent_path();
    }
}

#endif

} // namespace splat_transform::utility::platform_limits

namespace splat_transform::utility::threading {

#if defined(_WIN32)
struct ProcessorGroupInfo {
    WORD group = 0;
    DWORD active_count = 0;
    KAFFINITY active_mask = 0;
};

std::vector<ProcessorGroupInfo> query_windows_processor_groups() noexcept {
    std::vector<ProcessorGroupInfo> groups;
    try {
        const WORD group_count = GetActiveProcessorGroupCount();
        if (group_count <= 1) {
            return groups;
        }
        constexpr size_t MASK_BITS = sizeof(KAFFINITY) * 8;
        for (WORD g = 0; g < group_count; ++g) {
            const DWORD count = GetActiveProcessorCount(g);
            if (count > 0) {
                const KAFFINITY mask =
                    count >= MASK_BITS ? ~static_cast<KAFFINITY>(0) : ((static_cast<KAFFINITY>(1) << count) - 1);
                groups.push_back(ProcessorGroupInfo { .group = g, .active_count = count, .active_mask = mask });
            }
        }
    } catch (...) {
        groups.clear();
    }
    return groups;
}
#elif defined(__linux__)
size_t quota_to_cpus(int64_t quota, int64_t period) noexcept {
    const auto q = static_cast<uint64_t>(quota);
    const auto p = static_cast<uint64_t>(period);
    return std::max(1uz, static_cast<size_t>((q + p - 1) / p));
}

bool read_cgroup_v2_cpu_max(const std::filesystem::path& path, size_t& out_cap) {
    std::ifstream file(path);
    std::string quota_token;
    std::string period_token;
    if (!file || !(file >> quota_token >> period_token) || quota_token == "max") {
        return false;
    }
    int64_t quota = 0;
    int64_t period = 0;
    if (!platform_limits::parse_integer_token(quota_token, quota) ||
        !platform_limits::parse_integer_token(period_token, period) || quota <= 0 || period <= 0) {
        return false;
    }
    out_cap = quota_to_cpus(quota, period);
    return true;
}

bool apply_cgroup_v1_cpu_quota(const std::filesystem::path& v1_root, std::string_view rel_path, size_t& count) {
    bool applied = false;
    platform_limits::walk_cgroup_hierarchy(v1_root, rel_path, [&](const std::filesystem::path& dir) {
        int64_t quota = 0;
        int64_t period = 0;
        if (platform_limits::read_first_integer_file(dir / "cpu.cfs_quota_us", quota) &&
            platform_limits::read_first_integer_file(dir / "cpu.cfs_period_us", period) && quota > 0 && period > 0) {
            count = std::min(count, quota_to_cpus(quota, period));
            applied = true;
        }
    });
    return applied;
}
#endif

// Kept behind non-inline helpers so BMI importers never emit cross-module TLS references.
thread_local const void* active_pool_state = nullptr;

const void* current_pool_state() noexcept { return active_pool_state; }

void set_current_pool_state(const void* state) noexcept { active_pool_state = state; }

// Zero resolves lazily to automatic_thread_count() on first default_thread_count() call.
std::atomic<size_t> default_pool_thread_count { 0 };

export size_t effective_hardware_concurrency() noexcept {
    size_t count = 0;
    try {
#if defined(_WIN32)
        const DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        count = active > 0 ? static_cast<size_t>(active) : static_cast<size_t>(std::thread::hardware_concurrency());
        if (count == 0) {
            count = 1;
        }
        const size_t total_count = count;
        if (GetActiveProcessorGroupCount() <= 1) {
            DWORD_PTR proc_mask = 0;
            DWORD_PTR sys_mask = 0;
            if (GetProcessAffinityMask(GetCurrentProcess(), &proc_mask, &sys_mask) && proc_mask != 0) {
                const size_t affinity_count = static_cast<size_t>(std::popcount(static_cast<uintptr_t>(proc_mask)));
                if (affinity_count > 0) {
                    count = std::min(count, affinity_count);
                }
            }
        }
        JOBOBJECT_CPU_RATE_CONTROL_INFORMATION info {};
        if (platform_limits::query_current_job_object_info(
                static_cast<uint32_t>(JobObjectCpuRateControlInformation), info
            )) {
            constexpr DWORD HARD_CAP_MASK =
                JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
            if ((info.ControlFlags & HARD_CAP_MASK) == HARD_CAP_MASK && info.CpuRate > 0) {
                const uint64_t scaled =
                    (static_cast<uint64_t>(total_count) * static_cast<uint64_t>(info.CpuRate) + 9999ULL) / 10000ULL;
                count = std::min(count, std::max(1uz, static_cast<size_t>(scaled)));
            }
        }
#elif defined(__linux__)
        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (::sched_getaffinity(0, sizeof(mask), &mask) == 0) {
            const int affinity_count = CPU_COUNT(&mask);
            if (affinity_count > 0) {
                count = static_cast<size_t>(affinity_count);
            }
        }
        if (count == 0) {
            count = static_cast<size_t>(std::thread::hardware_concurrency());
        }
        if (count == 0) {
            count = 1;
        }

        const auto cg = platform_limits::parse_proc_self_cgroup("cpu");
        bool applied_cgroup_v2 = false;
        platform_limits::walk_cgroup_hierarchy(
            std::filesystem::path("/sys/fs/cgroup"), cg.has_v2 ? std::string_view(cg.v2_rel) : std::string_view {},
            [&](const std::filesystem::path& dir) {
                size_t capped = 0;
                if (read_cgroup_v2_cpu_max(dir / "cpu.max", capped)) {
                    count = std::min(count, capped);
                    applied_cgroup_v2 = true;
                }
            }
        );

        if (!applied_cgroup_v2) {
            const std::string_view rel = cg.has_v1 ? std::string_view(cg.v1_rel) : std::string_view {};
            if (!apply_cgroup_v1_cpu_quota(std::filesystem::path("/sys/fs/cgroup/cpu"), rel, count)) {
                apply_cgroup_v1_cpu_quota(std::filesystem::path("/sys/fs/cgroup/cpu,cpuacct"), rel, count);
            }
        }
#elif defined(__APPLE__)
        int32_t logical_cpu = 0;
        size_t len = sizeof(logical_cpu);
        if (::sysctlbyname("hw.logicalcpu", &logical_cpu, &len, nullptr, 0) == 0 && logical_cpu > 0) {
            count = static_cast<size_t>(logical_cpu);
        }
        if (count == 0) {
            count = static_cast<size_t>(std::thread::hardware_concurrency());
        }
#else
        count = static_cast<size_t>(std::thread::hardware_concurrency());
#endif
    } catch (...) {
        if (count == 0) {
            count = static_cast<size_t>(std::thread::hardware_concurrency());
        }
    }
    return std::max(1uz, count);
}

export size_t automatic_thread_count() noexcept {
    const size_t hw = effective_hardware_concurrency();
    return std::clamp(hw > 1 ? hw - 1 : 1uz, 1uz, 256uz);
}

export size_t default_thread_count() noexcept {
    size_t count = default_pool_thread_count.load(std::memory_order_acquire);
    if (count == 0) {
        const size_t auto_count = automatic_thread_count();
        size_t expected = 0;
        if (default_pool_thread_count.compare_exchange_strong(
                expected, auto_count, std::memory_order_acq_rel, std::memory_order_acquire
            )) {
            return auto_count;
        }
        return expected;
    }
    return count;
}

export class ThreadPool {
    using Task = std::function<void()>;

    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<Task> tasks;
        uint64_t completion_epoch = 0;
        size_t waiting_helpers = 0;
        bool stopped = false;
        std::vector<std::jthread> workers;

        void notify_task_completed() noexcept {
            bool wake_helpers = false;
            {
                std::lock_guard lock(this->mutex);
                if (this->waiting_helpers > 0) {
                    ++this->completion_epoch;
                    wake_helpers = true;
                }
            }
            if (wake_helpers) {
                this->cv.notify_all();
            }
        }

        void stop() noexcept {
            std::deque<Task> cancelled;
            {
                std::lock_guard lock(this->mutex);
                if (this->stopped) {
                    return;
                }
                this->stopped = true;
                ++this->completion_epoch;
                cancelled.swap(this->tasks);
            }
            // Destroy cancelled tasks outside mutex so broken promises propagate before joining workers.
            cancelled.clear();
            this->cv.notify_all();
            this->workers.clear();
        }

        ~State() noexcept { this->stop(); }
    };

public:
    explicit ThreadPool(size_t thread_count = default_thread_count()) : state_(std::make_unique<State>()) {
        thread_count = std::max(thread_count, 1uz);
        this->state_->workers.reserve(thread_count);

#if defined(_WIN32)
        const auto groups = query_windows_processor_groups();
        if (groups.size() > 1) {
            const uint64_t total_cpus = std::ranges::fold_left(
                groups, uint64_t { 0 }, [](uint64_t sum, const ProcessorGroupInfo& g) noexcept {
                    return sum + g.active_count;
                }
            );
            if (total_cpus > 0) {
                for (size_t i = 0; i < thread_count; ++i) {
                    const uint64_t target =
                        (static_cast<uint64_t>(i) * total_cpus) / static_cast<uint64_t>(thread_count);
                    uint64_t prefix = 0;
                    const ProcessorGroupInfo* chosen = &groups.back();
                    for (const auto& g : groups) {
                        prefix += g.active_count;
                        if (target < prefix) {
                            chosen = &g;
                            break;
                        }
                    }
                    GROUP_AFFINITY ga {};
                    ga.Group = chosen->group;
                    ga.Mask = chosen->active_mask;
                    this->state_->workers.emplace_back([state = this->state_.get(), ga] {
                        SetThreadGroupAffinity(GetCurrentThread(), &ga, nullptr);
                        worker_loop(state);
                    });
                }
                return;
            }
        }
#endif

        for (size_t i = 0; i < thread_count; ++i) {
            this->state_->workers.emplace_back(worker_loop, this->state_.get());
        }
    }

    ThreadPool(ThreadPool&& other) noexcept = default;
    ThreadPool& operator=(ThreadPool&& other) noexcept = default;
    ~ThreadPool() noexcept = default;

    ThreadPool(const ThreadPool& other) = delete;
    ThreadPool& operator=(const ThreadPool& other) = delete;

    template<
        typename F, typename... Args,
        typename ReturnType = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>>
        requires std::invocable<std::decay_t<F>, std::decay_t<Args>...>
    std::future<ReturnType> submit_task(F&& f, Args&&... args) {
        auto task = std::make_shared<std::packaged_task<ReturnType()>>(
            [function = std::forward<F>(f), ... arguments = std::forward<Args>(args)]() mutable -> ReturnType {
                return std::invoke(std::move(function), std::move(arguments)...);
            }
        );
        auto future = task->get_future();
        this->enqueue_task([task = std::move(task)] { (*task)(); });
        return future;
    }

    size_t thread_count() const noexcept { return this->state_ ? this->state_->workers.size() : 0; }

    bool owns_current_thread() const noexcept { return this->state_ && current_pool_state() == this->state_.get(); }

    template<typename T>
    void wait(std::future<T>& future) {
        if (!this->owns_current_thread()) {
            future.wait();
            return;
        }
        auto* state = this->state_.get();
        // A worker waiting on child work pops LIFO from the same pool to avoid deadlocking
        // nested jobs, and waits on the shared CV until new work or a task completion arrives.
        for (;;) {
            const auto status = future.wait_for(std::chrono::seconds(0));
            if (status == std::future_status::ready) {
                return;
            }
            if (status == std::future_status::deferred) {
                future.wait();
                return;
            }
            Task task;
            {
                std::unique_lock lock(state->mutex);
                if (!state->stopped && !state->tasks.empty()) {
                    task = std::move(state->tasks.back());
                    state->tasks.pop_back();
                } else {
                    if (future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                        return;
                    }
                    if (state->stopped) {
                        lock.unlock();
                        future.wait();
                        return;
                    }
                    const uint64_t seen_epoch = state->completion_epoch;
                    ++state->waiting_helpers;
                    struct HelperGuard {
                        size_t& count;
                        ~HelperGuard() noexcept { --this->count; }
                    } guard { state->waiting_helpers };
                    state->cv.wait(lock, [&] {
                        return state->stopped || !state->tasks.empty() || state->completion_epoch != seen_epoch ||
                               future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                    });
                    continue;
                }
            }
            task();
            state->notify_task_completed();
        }
    }

    template<typename T>
    T get(std::future<T>& future) {
        this->wait(future);
        return future.get();
    }

    void stop() noexcept {
        if (this->state_) {
            this->state_->stop();
        }
    }

private:
    static void worker_loop(State* state) {
        set_current_pool_state(state);
        struct ThreadLocalReset {
            ~ThreadLocalReset() noexcept { set_current_pool_state(nullptr); }
        } tls_reset;

        std::unique_lock lock(state->mutex);
        for (;;) {
            state->cv.wait(lock, [&] { return state->stopped || !state->tasks.empty(); });
            if (state->stopped) {
                return;
            }
            Task task = std::move(state->tasks.front());
            state->tasks.pop_front();
            lock.unlock();

            task();

            lock.lock();
            if (state->waiting_helpers > 0) {
                ++state->completion_epoch;
                lock.unlock();
                state->cv.notify_all();
                lock.lock();
            }
        }
    }

    void enqueue_task(Task task) {
        auto* state = this->state_.get();
        if (!state) {
            throw std::runtime_error("Cannot submit tasks to stopped thread pool");
        }
        {
            std::lock_guard lock(state->mutex);
            if (state->stopped) {
                throw std::runtime_error("Cannot submit tasks to stopped thread pool");
            }
            state->tasks.push_back(std::move(task));
        }
        state->cv.notify_one();
    }

    std::unique_ptr<State> state_;
};

std::mutex default_pool_mutex;
std::atomic<ThreadPool*> initialized_default_pool { nullptr };

// Called on the pipeline thread before any CPU work starts. Passing 0 resets to automatic_thread_count().
export void configure_default_pool(size_t thread_count) noexcept {
    const size_t hw = effective_hardware_concurrency();
    const size_t max_workers = hw > 1 ? hw - 1 : 1uz;
    const size_t target = thread_count == 0 ? automatic_thread_count() : std::clamp(thread_count, 1uz, max_workers);
    std::lock_guard lock(default_pool_mutex);
    default_pool_thread_count.store(target, std::memory_order_release);
    if (ThreadPool* pool = initialized_default_pool.load(std::memory_order_acquire)) {
        if (pool->thread_count() != target && !pool->owns_current_thread()) {
            try {
                ThreadPool next(target);
                *pool = std::move(next);
            } catch (...) {
                default_pool_thread_count.store(pool->thread_count(), std::memory_order_release);
            }
        }
    }
}

// C++ initializes this process-wide pool on the first call, including concurrent calls.
export ThreadPool& default_pool() {
    static ThreadPool* const ptr = []() -> ThreadPool* {
        std::lock_guard lock(default_pool_mutex);
        static ThreadPool pool(default_thread_count());
        initialized_default_pool.store(&pool, std::memory_order_release);
        return &pool;
    }();
    return *ptr;
}

// Waits for submitted tasks during exception unwinding as well as normal returns,
// so task captures cannot outlive their caller's input buffers and local state.
export template<typename T>
class TaskGroup {
public:
    explicit TaskGroup(ThreadPool& pool, size_t capacity = 0) : pool_(pool) { this->futures_.reserve(capacity); }
    ~TaskGroup() {
        for (auto& future : this->futures_) {
            if (future.valid()) {
                this->pool_.wait(future);
            }
        }
    }
    TaskGroup(const TaskGroup&) = delete;
    TaskGroup& operator=(const TaskGroup&) = delete;
    template<typename F, typename... Args>
        requires std::invocable<std::decay_t<F>, std::decay_t<Args>...> &&
                 std::same_as<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>, T>
    void submit(F&& function, Args&&... args) {
        auto future = this->pool_.submit_task(std::forward<F>(function), std::forward<Args>(args)...);
        try {
            this->futures_.push_back(std::move(future));
        } catch (...) {
            if (future.valid()) {
                this->pool_.wait(future);
            }
            throw;
        }
    }
    size_t size() const noexcept { return this->futures_.size(); }
    T get(size_t index) { return this->pool_.get(this->futures_[index]); }

private:
    ThreadPool& pool_;
    std::vector<std::future<T>> futures_;
};

// Bound the queue to at most one helper task per worker while running work on the calling
// thread as well. TaskGroup supports calls made by a worker of the same pool and joins every
// helper before unwinding.
export template<std::invocable<size_t, size_t> F>
void parallel_chunks(size_t count, size_t grain, F&& fn, size_t worker_limit = 0) {
    if (count == 0) {
        return;
    }
    grain = std::max(grain, 1uz);
    if (worker_limit == 1 || count <= grain) {
        fn(0uz, count);
        return;
    }
    auto& pool = default_pool();
    const size_t pool_threads = pool.thread_count();
    if (pool_threads <= 1) {
        fn(0uz, count);
        return;
    }
    const size_t num_chunks = (count - 1) / grain + 1;
    const size_t max_workers = worker_limit > 0 ? std::min(pool_threads, worker_limit) : pool_threads;
    const size_t workers = std::min(max_workers, num_chunks);
    if (workers <= 1) {
        fn(0uz, count);
        return;
    }

    std::atomic<size_t> next_chunk { 0 };
    auto run_worker = [&] {
        for (size_t chunk = next_chunk.fetch_add(1, std::memory_order_relaxed); chunk < num_chunks;
            chunk = next_chunk.fetch_add(1, std::memory_order_relaxed)) {
            const size_t begin = chunk * grain;
            const size_t end = begin + std::min(grain, count - begin);
            fn(begin, end);
        }
    };
    TaskGroup<void> tasks(pool, workers - 1);
    for (size_t w = 1; w < workers; ++w) {
        tasks.submit(run_worker);
    }
    run_worker();
    for (size_t i = 0; i < tasks.size(); ++i) {
        tasks.get(i);
    }
}

} // namespace splat_transform::utility::threading
