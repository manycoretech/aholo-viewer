module;
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
#include <Psapi.h>
#undef ERROR
#undef DELETE
#undef interface
#undef near
#undef far
#undef small
#elif defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <dlfcn.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

export module splat_transform.storage.memory_budget;

import std;
import splat_transform.utility;

namespace splat_transform::storage {

inline constexpr uint64_t FALLBACK_TOTAL_BYTES = 1024ULL * 1024ULL * 1024ULL;

std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

uint64_t checked_scale_decimal(
    std::string_view number_str, uint64_t multiplier, bool is_percent, uint64_t base_bytes
) {
    if (number_str.empty()) {
        throw std::invalid_argument("Empty numeric value in memory limit specification");
    }
    if (!is_percent && !number_str.contains('.')) {
        const char* const begin = number_str.data();
        const char* const end = begin + number_str.size();
        uint64_t value = 0;
        const auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc {} || ptr != end) {
            throw std::invalid_argument("Integer overflow or invalid number in memory limit specification");
        }
        if (value == 0) {
            return 0;
        }
        if (multiplier > 0 && value > std::numeric_limits<uint64_t>::max() / multiplier) {
            throw std::invalid_argument("Memory limit overflows 64-bit byte count");
        }
        return value * multiplier;
    }

    // Parse fixed-point decimal manually instead of floating-point std::from_chars so
    // AppleClang with MACOSX_DEPLOYMENT_TARGET=13.0 stays compatible (< 13.3 libc++).
    double int_part = 0.0;
    double frac_part = 0.0;
    double frac_scale = 1.0;
    bool seen_dot = false;
    bool seen_digit = false;
    bool seen_nonzero = false;
    for (const char ch : number_str) {
        if (ch == '.') {
            if (seen_dot) {
                throw std::invalid_argument("Malformed numeric value in memory limit specification");
            }
            seen_dot = true;
        } else if (ch >= '0' && ch <= '9') {
            seen_digit = true;
            const double digit = static_cast<double>(ch - '0');
            if (ch != '0') {
                seen_nonzero = true;
            }
            if (seen_dot) {
                if (frac_scale < 1e300) {
                    frac_part = frac_part * 10.0 + digit;
                    frac_scale *= 10.0;
                }
            } else {
                int_part = int_part * 10.0 + digit;
            }
        } else {
            throw std::invalid_argument("Malformed numeric value in memory limit specification");
        }
    }
    const double parsed = int_part + (frac_part / frac_scale);
    if (!seen_digit || !std::isfinite(parsed) || parsed < 0.0 || (seen_nonzero && parsed == 0.0)) {
        throw std::invalid_argument("Malformed numeric value in memory limit specification");
    }
    if (parsed == 0.0) {
        if (is_percent) {
            throw std::invalid_argument("Percentage memory limit must be in (0%, 100%]");
        }
        return 0;
    }
    if (is_percent && parsed > 100.0) {
        throw std::invalid_argument("Percentage memory limit must be in (0%, 100%]");
    }

    const long double bytes_ld =
        is_percent ? (static_cast<long double>(base_bytes) * static_cast<long double>(parsed)) / 100.0L
                   : static_cast<long double>(parsed) * static_cast<long double>(multiplier);
    if (!std::isfinite(bytes_ld) || bytes_ld < 1.0L ||
        bytes_ld >= static_cast<long double>(std::numeric_limits<uint64_t>::max())) {
        throw std::invalid_argument("Computed memory limit is out of valid range");
    }
    return static_cast<uint64_t>(bytes_ld);
}

#if defined(__linux__)
uint64_t read_stat_key_value(const std::filesystem::path& path, std::string_view key) {
    std::ifstream file(path);
    if (!file) {
        return 0;
    }
    std::string line_key;
    uint64_t value = 0;
    while (file >> line_key >> value) {
        if (line_key == key) {
            return value;
        }
    }
    return 0;
}
#endif

export inline void atomic_saturating_sub(std::atomic<uint64_t>& target, uint64_t delta) noexcept {
    if (delta == 0) {
        return;
    }
    uint64_t current = target.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t next = current > delta ? (current - delta) : 0;
        if (target.compare_exchange_weak(current, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

export struct SystemMemoryInfo {
    uint64_t total_physical_bytes = 0;
    uint64_t available_physical_bytes = 0;
};

export SystemMemoryInfo query_system_memory() noexcept {
    SystemMemoryInfo info {};
    try {
#if defined(_WIN32)
        MEMORYSTATUSEX status {};
        status.dwLength = sizeof(status);
        if (GlobalMemoryStatusEx(&status)) {
            info.total_physical_bytes = static_cast<uint64_t>(status.ullTotalPhys);
            uint64_t avail = static_cast<uint64_t>(status.ullAvailPhys);
            if (status.ullAvailVirtual > 0) {
                avail = std::min(avail, static_cast<uint64_t>(status.ullAvailVirtual));
            }

            JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext {};
            if (utility::platform_limits::query_current_job_object_info(
                    static_cast<uint32_t>(JobObjectExtendedLimitInformation), ext
                )) {
                uint64_t current_commit = 0;
                PROCESS_MEMORY_COUNTERS_EX pmc {};
                pmc.cb = sizeof(pmc);
                if (GetProcessMemoryInfo(
                        GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)
                    )) {
                    current_commit = static_cast<uint64_t>(pmc.PrivateUsage);
                }
                const DWORD flags = ext.BasicLimitInformation.LimitFlags;
                auto apply_job_limit = [&](DWORD flag, SIZE_T raw_limit) {
                    if ((flags & flag) != 0 && raw_limit > 0) {
                        const auto limit = static_cast<uint64_t>(raw_limit);
                        const uint64_t remaining = limit > current_commit ? (limit - current_commit) : 0;
                        avail = std::min(avail, remaining);
                        info.total_physical_bytes = std::min(info.total_physical_bytes, limit);
                    }
                };
                apply_job_limit(JOB_OBJECT_LIMIT_PROCESS_MEMORY, ext.ProcessMemoryLimit);
                apply_job_limit(JOB_OBJECT_LIMIT_JOB_MEMORY, ext.JobMemoryLimit);
            }
            info.available_physical_bytes = avail;
        }
#elif defined(__linux__)
        uint64_t mem_total = 0;
        uint64_t mem_available = 0;
        uint64_t mem_free = 0;
        uint64_t buffers = 0;
        uint64_t cached = 0;
        bool has_mem_available = false;

        {
            std::ifstream meminfo("/proc/meminfo");
            std::string line;
            while (std::getline(meminfo, line)) {
                std::istringstream iss(line);
                std::string key;
                uint64_t value_kb = 0;
                if (!(iss >> key >> value_kb)) {
                    continue;
                }
                const uint64_t bytes = value_kb * 1024ULL;
                if (key == "MemTotal:") {
                    mem_total = bytes;
                } else if (key == "MemAvailable:") {
                    mem_available = bytes;
                    has_mem_available = true;
                } else if (key == "MemFree:") {
                    mem_free = bytes;
                } else if (key == "Buffers:") {
                    buffers = bytes;
                } else if (key == "Cached:") {
                    cached = bytes;
                }
            }
        }

        uint64_t total = mem_total;
        uint64_t avail = has_mem_available ? mem_available : (mem_free + buffers + cached);

        const auto cg = utility::platform_limits::parse_proc_self_cgroup("memory");
        bool applied_cgroup_v2 = false;
        const std::filesystem::path cgroup_root("/sys/fs/cgroup");
        if (cg.has_v2 || std::filesystem::exists(cgroup_root / "memory.max")) {
            utility::platform_limits::walk_cgroup_hierarchy(
                cgroup_root, cg.has_v2 ? std::string_view(cg.v2_rel) : std::string_view {},
                [&](const std::filesystem::path& dir) {
                    uint64_t limit = 0;
                    if (utility::platform_limits::read_first_integer_file(dir / "memory.max", limit) && limit > 0) {
                        uint64_t current = 0;
                        utility::platform_limits::read_first_integer_file(dir / "memory.current", current);
                        const uint64_t inactive_file = read_stat_key_value(dir / "memory.stat", "inactive_file");
                        const uint64_t non_reclaimable = current > inactive_file ? (current - inactive_file) : 0;
                        const uint64_t cgroup_avail = limit > non_reclaimable ? (limit - non_reclaimable) : 0;
                        avail = avail > 0 ? std::min(avail, cgroup_avail) : cgroup_avail;
                        total = total > 0 ? std::min(total, limit) : limit;
                        applied_cgroup_v2 = true;
                    }
                }
            );
        }

        if (!applied_cgroup_v2) {
            constexpr uint64_t UNLIMITED_CGROUP_V1 = 1ULL << 60;
            utility::platform_limits::walk_cgroup_hierarchy(
                std::filesystem::path("/sys/fs/cgroup/memory"),
                cg.has_v1 ? std::string_view(cg.v1_rel) : std::string_view {},
                [&](const std::filesystem::path& dir) {
                    uint64_t limit = 0;
                    if (utility::platform_limits::read_first_integer_file(dir / "memory.limit_in_bytes", limit) &&
                        limit > 0 && limit < UNLIMITED_CGROUP_V1) {
                        uint64_t usage = 0;
                        utility::platform_limits::read_first_integer_file(dir / "memory.usage_in_bytes", usage);
                        uint64_t inactive_file = read_stat_key_value(dir / "memory.stat", "total_inactive_file");
                        if (inactive_file == 0) {
                            inactive_file = read_stat_key_value(dir / "memory.stat", "inactive_file");
                        }
                        const uint64_t non_reclaimable = usage > inactive_file ? (usage - inactive_file) : 0;
                        const uint64_t cgroup_avail = limit > non_reclaimable ? (limit - non_reclaimable) : 0;
                        avail = avail > 0 ? std::min(avail, cgroup_avail) : cgroup_avail;
                        total = total > 0 ? std::min(total, limit) : limit;
                    }
                }
            );
        }

        rlimit as_limit {};
        if (getrlimit(RLIMIT_AS, &as_limit) == 0 && as_limit.rlim_cur != RLIM_INFINITY && as_limit.rlim_cur > 0) {
            uint64_t vm_bytes = 0;
            const long page_size = sysconf(_SC_PAGESIZE);
            std::ifstream statm("/proc/self/statm");
            uint64_t vm_pages = 0;
            if (statm >> vm_pages && page_size > 0) {
                vm_bytes = vm_pages * static_cast<uint64_t>(page_size);
            }
            const uint64_t rlim_bytes = static_cast<uint64_t>(as_limit.rlim_cur);
            const uint64_t rlim_avail = rlim_bytes > vm_bytes ? (rlim_bytes - vm_bytes) : 0;
            avail = avail > 0 ? std::min(avail, rlim_avail) : rlim_avail;
        }

        info.total_physical_bytes = total;
        info.available_physical_bytes = avail;
#elif defined(__APPLE__)
        uint64_t hw_mem = 0;
        size_t hw_mem_len = sizeof(hw_mem);
        if (sysctlbyname("hw.memsize", &hw_mem, &hw_mem_len, nullptr, 0) == 0) {
            info.total_physical_bytes = hw_mem;
        }

        uint64_t avail = 0;
        vm_size_t page_size = 0;
        const mach_port_t host = mach_host_self();
        if (host != MACH_PORT_NULL) {
            if (host_page_size(host, &page_size) == KERN_SUCCESS && page_size > 0) {
                vm_statistics64_data_t vm_stat {};
                mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
                if (host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm_stat), &count) ==
                    KERN_SUCCESS) {
                    const uint64_t reclaimable_pages = static_cast<uint64_t>(vm_stat.free_count) +
                                                       static_cast<uint64_t>(vm_stat.inactive_count) +
                                                       static_cast<uint64_t>(vm_stat.purgeable_count);
                    avail = reclaimable_pages * static_cast<uint64_t>(page_size);
                }
            }
            mach_port_deallocate(mach_task_self(), host);
        }

        using OsProcAvailableMemoryFn = size_t (*)();
        if (const auto proc_avail_fn =
                reinterpret_cast<OsProcAvailableMemoryFn>(dlsym(RTLD_DEFAULT, "os_proc_available_memory"))) {
            const uint64_t proc_avail = static_cast<uint64_t>(proc_avail_fn());
            if (proc_avail > 0) {
                avail = avail > 0 ? std::min(avail, proc_avail) : proc_avail;
            }
        }

        if (info.total_physical_bytes > 0 && avail > info.total_physical_bytes) {
            avail = info.total_physical_bytes;
        }
        info.available_physical_bytes = avail;
#endif
    } catch (...) {
        // Keep noexcept contract; fallback logic below fills missing fields.
    }

    if (info.total_physical_bytes == 0) {
        info.total_physical_bytes =
            info.available_physical_bytes > 0 ? info.available_physical_bytes : FALLBACK_TOTAL_BYTES;
        if (info.available_physical_bytes == 0) {
            info.available_physical_bytes = FALLBACK_TOTAL_BYTES / 2;
        }
    } else if (info.available_physical_bytes > info.total_physical_bytes) {
        info.available_physical_bytes = info.total_physical_bytes;
    }

    return info;
}

// Parses specs like "16G", "16GiB", "16GB", "8192M", "536870912", "50%", or "0".
// Hybrid percentage & unlimited rule:
// - Empty spec defaults to default_available_ratio (80%) of mem.available_physical_bytes.
// - Explicit 0 with no suffix or any byte/size suffix (e.g. "0", "0B", "0GB", "0.0")
//   returns 0 (Unlimited / Pure In-Memory Mode).
// - Explicit percentage specs (e.g. "50%") scale mem.total_physical_bytes (falling back to
//   mem.available_physical_bytes only if mem.total_physical_bytes == 0).
// Throws std::invalid_argument on "0%", negative values, or malformed specs.
export uint64_t parse_memory_limit_spec(
    std::string_view spec,
    const SystemMemoryInfo& mem = query_system_memory(),
    double default_available_ratio = 0.80
) {
    const uint64_t available_bytes = mem.available_physical_bytes;
    const uint64_t total_bytes = mem.total_physical_bytes;
    const std::string_view trimmed = trim_ascii(spec);
    if (trimmed.empty()) {
        if (!std::isfinite(default_available_ratio) || default_available_ratio <= 0.0 ||
            default_available_ratio > 1.0) {
            throw std::invalid_argument("default_available_ratio must be in (0, 1]");
        }
        const long double bytes_ld =
            static_cast<long double>(available_bytes) * static_cast<long double>(default_available_ratio);
        if (!std::isfinite(bytes_ld) || bytes_ld < 1.0L) {
            throw std::invalid_argument("Available memory bytes must be positive to compute default memory limit");
        }
        return static_cast<uint64_t>(bytes_ld);
    }

    size_t split = 0;
    while (split < trimmed.size() && ((trimmed[split] >= '0' && trimmed[split] <= '9') || trimmed[split] == '.')) {
        ++split;
    }
    const std::string_view number_part = trimmed.substr(0, split);
    const std::string_view unit_part = trim_ascii(trimmed.substr(split));

    if (number_part.empty()) {
        throw std::invalid_argument("Invalid memory limit specification: missing numeric prefix");
    }

    if (unit_part == "%") {
        const uint64_t percent_base = total_bytes > 0 ? total_bytes : available_bytes;
        return checked_scale_decimal(number_part, 1, true, percent_base);
    }

    const std::string unit = utility::lower(unit_part);
    uint64_t multiplier = 0;
    if (unit.empty() || unit == "b") {
        multiplier = 1ULL;
    } else if (unit == "k" || unit == "kb" || unit == "kib") {
        multiplier = 1024ULL;
    } else if (unit == "m" || unit == "mb" || unit == "mib") {
        multiplier = 1024ULL * 1024ULL;
    } else if (unit == "g" || unit == "gb" || unit == "gib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL;
    } else if (unit == "t" || unit == "tb" || unit == "tib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    } else {
        throw std::invalid_argument("Unknown memory limit unit: " + std::string(unit_part));
    }

    return checked_scale_decimal(number_part, multiplier, false, available_bytes);
}

export class ScopedReservation;

export class MemoryBudget {
public:
    using EvictCallback = std::move_only_function<uint64_t(uint64_t bytes_needed)>;

    explicit MemoryBudget(uint64_t limit_bytes, EvictCallback evict_callback = {})
        : limit_bytes_(limit_bytes), evict_callback_(std::move(evict_callback)) {}

    uint64_t limit_bytes() const noexcept { return this->limit_bytes_; }
    bool is_unlimited() const noexcept { return this->limit_bytes_ == 0; }

    uint64_t cache_bytes() const noexcept { return this->cache_bytes_.load(std::memory_order_relaxed); }
    uint64_t reserved_bytes() const noexcept { return this->reserved_bytes_.load(std::memory_order_relaxed); }
    uint64_t used_bytes() const noexcept { return this->cache_bytes() + this->reserved_bytes(); }
    uint64_t headroom_bytes() const noexcept {
        const uint64_t limit = this->limit_bytes();
        if (limit == 0) {
            return std::numeric_limits<uint64_t>::max();
        }
        const uint64_t used = this->used_bytes();
        return limit > used ? (limit - used) : 0;
    }

    // Proactively evicts L1 cache pages if needed, then records compute reservation.
    ScopedReservation reserve_compute(uint64_t bytes);

    // Internal cache frame accounting hooks used by TieredCache.
    void acquire_cache_bytes(uint64_t bytes) noexcept {
        if (bytes > 0) {
            this->cache_bytes_.fetch_add(bytes, std::memory_order_acq_rel);
        }
    }

    void release_cache_bytes(uint64_t bytes) noexcept { atomic_saturating_sub(this->cache_bytes_, bytes); }

    void release_compute_bytes(uint64_t bytes) noexcept { atomic_saturating_sub(this->reserved_bytes_, bytes); }

    // Computes safe worker count in [1, max_workers] so per_worker_bytes fits comfortably within budget.
    uint32_t recommended_concurrency(uint64_t per_worker_bytes, uint32_t max_workers) const noexcept {
        if (max_workers <= 1) {
            return 1;
        }
        if (this->is_unlimited() || per_worker_bytes == 0) {
            return max_workers;
        }
        const uint64_t limit = this->limit_bytes();
        // Reserve ~10% of the budget for C++ runtime/allocator/heap overhead.
        const uint64_t effective_limit = (limit / 10) * 9 + ((limit % 10) * 9) / 10;
        const uint64_t reserved = this->reserved_bytes();
        if (effective_limit <= reserved) {
            return 1;
        }
        const uint64_t available = effective_limit - reserved;
        // Leave 25% headroom for L1 cache frames and transient buffers.
        const uint64_t usable = (available / 4) * 3 + ((available % 4) * 3) / 4;
        const uint64_t workers = usable / per_worker_bytes;
        return static_cast<uint32_t>(std::clamp<uint64_t>(workers, 1, static_cast<uint64_t>(max_workers)));
    }

private:
    const uint64_t limit_bytes_ = 0;
    EvictCallback evict_callback_;
    std::atomic<uint64_t> cache_bytes_ { 0 };
    std::atomic<uint64_t> reserved_bytes_ { 0 };
};

export class ScopedReservation {
public:
    ScopedReservation() noexcept = default;
    ScopedReservation(MemoryBudget* budget, uint64_t bytes) noexcept
        : budget_(budget != nullptr && bytes > 0 ? budget : nullptr), bytes_(budget != nullptr ? bytes : 0) {}
    ScopedReservation(const ScopedReservation&) = delete;
    ScopedReservation& operator=(const ScopedReservation&) = delete;
    ScopedReservation(ScopedReservation&& other) noexcept
        : budget_(std::exchange(other.budget_, nullptr)), bytes_(std::exchange(other.bytes_, 0)) {}
    ScopedReservation& operator=(ScopedReservation&& other) noexcept {
        if (this != &other) {
            this->release();
            this->budget_ = std::exchange(other.budget_, nullptr);
            this->bytes_ = std::exchange(other.bytes_, 0);
        }
        return *this;
    }
    ~ScopedReservation() noexcept { this->release(); }

    void release() noexcept {
        if (this->budget_ != nullptr && this->bytes_ > 0) {
            this->budget_->release_compute_bytes(this->bytes_);
        }
        this->budget_ = nullptr;
        this->bytes_ = 0;
    }

    void shrink_to(uint64_t new_bytes) noexcept {
        if (this->budget_ == nullptr || new_bytes >= this->bytes_) {
            return;
        }
        const uint64_t delta = this->bytes_ - new_bytes;
        this->bytes_ = new_bytes;
        this->budget_->release_compute_bytes(delta);
        if (this->bytes_ == 0) {
            this->budget_ = nullptr;
        }
    }

    uint64_t bytes() const noexcept { return this->bytes_; }
    explicit operator bool() const noexcept { return this->budget_ != nullptr && this->bytes_ > 0; }

private:
    MemoryBudget* budget_ = nullptr;
    uint64_t bytes_ = 0;
};

ScopedReservation MemoryBudget::reserve_compute(uint64_t bytes) {
    if (bytes == 0) {
        return {};
    }
    this->reserved_bytes_.fetch_add(bytes, std::memory_order_acq_rel);
    ScopedReservation reservation(this, bytes);

    const uint64_t limit = this->limit_bytes();
    if (limit == 0 || !this->evict_callback_) {
        return reservation;
    }
    const uint64_t used = this->used_bytes();
    if (used > limit) {
        this->evict_callback_(used - limit);
    }
    return reservation;
}

} // namespace splat_transform::storage
