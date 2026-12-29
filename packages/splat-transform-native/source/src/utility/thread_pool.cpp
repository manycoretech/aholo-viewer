#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <utility/thread_pool.h>
#include "utility/platform_limits.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

#if defined(__linux__)
#include <sched.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace splat_transform::utility::threading {
namespace {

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
    return std::max<size_t>(1, static_cast<size_t>((q + p - 1) / p));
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

// Zero resolves lazily to automatic_thread_count() on first default_thread_count() call.
std::atomic<size_t> default_pool_thread_count { 0 };
std::mutex default_pool_mutex;
std::atomic<ThreadPool*> initialized_default_pool { nullptr };

} // namespace

thread_local ThreadPool::State* ThreadPool::current_state_ = nullptr;

size_t effective_hardware_concurrency() noexcept {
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
        if (platform_limits::query_current_job_object_info(JobObjectCpuRateControlInformation, info)) {
            constexpr DWORD HARD_CAP_MASK =
                JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
            if ((info.ControlFlags & HARD_CAP_MASK) == HARD_CAP_MASK && info.CpuRate > 0) {
                const uint64_t scaled =
                    (static_cast<uint64_t>(total_count) * static_cast<uint64_t>(info.CpuRate) + 9999ULL) / 10000ULL;
                count = std::min<size_t>(count, std::max<size_t>(1, static_cast<size_t>(scaled)));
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
    return std::max<size_t>(1, count);
}

size_t automatic_thread_count() noexcept {
    const size_t hw = effective_hardware_concurrency();
    return std::clamp<size_t>(hw > 1 ? hw - 1 : 1, 1, 256);
}

size_t default_thread_count() noexcept {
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

void configure_default_pool(size_t thread_count) noexcept {
    const size_t hw = effective_hardware_concurrency();
    const size_t max_workers = hw > 1 ? hw - 1 : 1;
    const size_t target =
        thread_count == 0 ? automatic_thread_count() : std::clamp<size_t>(thread_count, 1, max_workers);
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

ThreadPool& default_pool() {
    static ThreadPool* const ptr = []() -> ThreadPool* {
        std::lock_guard lock(default_pool_mutex);
        static ThreadPool pool(default_thread_count());
        initialized_default_pool.store(&pool, std::memory_order_release);
        return &pool;
    }();
    return *ptr;
}

ThreadPool::ThreadPool(size_t thread_count) : state_(std::make_unique<State>()) {
    thread_count = std::max(thread_count, size_t { 1 });
    this->state_->workers.reserve(thread_count);

#if defined(_WIN32)
    const auto groups = query_windows_processor_groups();
    if (groups.size() > 1) {
        uint64_t total_cpus = 0;
        for (const auto& g : groups) {
            total_cpus += g.active_count;
        }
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

ThreadPool::ThreadPool(ThreadPool&& other) noexcept = default;
ThreadPool& ThreadPool::operator=(ThreadPool&& other) noexcept = default;
ThreadPool::~ThreadPool() noexcept = default;

size_t ThreadPool::thread_count() const noexcept { return this->state_ ? this->state_->workers.size() : 0; }

bool ThreadPool::owns_current_thread() const noexcept { return this->state_ && current_state_ == this->state_.get(); }

void ThreadPool::State::notify_task_completed() noexcept {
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

void ThreadPool::enqueue_task(Task task) {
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

void ThreadPool::stop() noexcept {
    if (this->state_) {
        this->state_->stop();
    }
}

void ThreadPool::State::stop() noexcept {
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

ThreadPool::State::~State() noexcept { this->stop(); }

void ThreadPool::worker_loop(State* state) {
    current_state_ = state;
    struct ThreadLocalReset {
        ~ThreadLocalReset() noexcept { current_state_ = nullptr; }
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
} // namespace splat_transform::utility::threading
