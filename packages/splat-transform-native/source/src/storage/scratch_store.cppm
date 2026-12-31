module;
#include <zstd.h>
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
#else
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>
#endif

export module splat_transform.storage.scratch_store;

import std;
import splat_transform.utility;
import splat_transform.storage.schema;
import splat_transform.storage.memory_budget;

namespace splat_transform::storage {

inline constexpr size_t EXTENT_ALIGNMENT = PAGE_ALIGNMENT;
inline constexpr size_t COMPRESSION_MIN_BYTES = 65536;
inline constexpr size_t MAX_RETAINED_SLOT_SCRATCH_BYTES = 20ULL << 20; // 20 MiB cap covers 65536-row SH4 ZSTD_compressBound
inline constexpr uint64_t SMALL_MEMORY_LIMIT_THRESHOLD = 256ULL << 20;
inline constexpr uint64_t BYTES_PER_ZSTD_SLOT_BUDGET = 160ULL << 20;
inline constexpr int32_t ZSTD_SCRATCH_LEVEL = -4;
inline constexpr size_t MAX_IO_CHUNK_BYTES = 1ULL << 30; // 1 GiB per syscall
inline constexpr uint64_t SPACE_RECHECK_INTERVAL = 16ULL * 1024ULL * 1024ULL;

#if !defined(_WIN32)
static_assert(sizeof(off_t) >= 8, "64-bit off_t is required for multi-gigabyte scratch files");
#endif

uint64_t current_process_id() noexcept {
#if defined(_WIN32)
    return static_cast<uint64_t>(GetCurrentProcessId());
#else
    return static_cast<uint64_t>(::getpid());
#endif
}

std::string unique_session_dirname() {
    static std::atomic<uint64_t> session_counter { 0 };
    const uint64_t seq = session_counter.fetch_add(1, std::memory_order_relaxed);
    return "splat-transform-cache-" + std::to_string(current_process_id()) + "-" + std::to_string(seq);
}

std::string unique_scratch_filename() {
    static std::atomic<uint64_t> file_counter { 0 };
    const uint64_t seq = file_counter.fetch_add(1, std::memory_order_relaxed);
    const auto now_ns = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    uint64_t rand_bits = 0;
    try {
        std::random_device rd;
        rand_bits = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    } catch (...) {
        rand_bits = now_ns ^ (seq * 0x9E3779B97F4A7C15ULL);
    }
    return "scratch_" + std::to_string(seq) + "_" + std::to_string(rand_bits ^ now_ns) + ".tmp";
}

bool retry_remove_dir(const std::filesystem::path& path, bool recursive, std::error_code& out_ec) noexcept {
    out_ec.clear();
    constexpr std::array<int, 6> RETRY_DELAYS_MS { 1, 2, 5, 10, 20, 40 };
    auto try_once = [&](std::error_code& ec) {
        if (recursive) {
            std::filesystem::remove_all(path, ec);
        } else {
            std::filesystem::remove(path, ec);
        }
    };
    auto is_non_empty_base = [&]() -> bool {
        if (recursive) {
            return false;
        }
        std::error_code empty_ec;
        return !std::filesystem::is_empty(path, empty_ec) && !empty_ec;
    };

    std::error_code ec;
    try_once(ec);
    for (int delay_ms : RETRY_DELAYS_MS) {
        std::error_code exists_ec;
        if (!std::filesystem::exists(path, exists_ec) && !exists_ec) {
            return true;
        }
        if (is_non_empty_base()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        ec.clear();
        try_once(ec);
    }

    std::error_code exists_ec;
    if (!std::filesystem::exists(path, exists_ec) && !exists_ec) {
        return true;
    }
    if (is_non_empty_base()) {
        return true;
    }
    out_ec = ec ? ec : exists_ec;
    return false;
}

#if defined(_WIN32)
struct ThreadLocalEvent {
    HANDLE handle = nullptr;

    ThreadLocalEvent() {
        this->handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (this->handle == nullptr) {
            throw std::system_error(
                static_cast<int32_t>(GetLastError()), std::system_category(), "CreateEventW failed for ScratchStore"
            );
        }
    }

    ~ThreadLocalEvent() {
        if (this->handle != nullptr) {
            CloseHandle(this->handle);
        }
    }

    ThreadLocalEvent(const ThreadLocalEvent&) = delete;
    ThreadLocalEvent& operator=(const ThreadLocalEvent&) = delete;
};

HANDLE thread_local_io_event() {
    thread_local ThreadLocalEvent event;
    return event.handle;
}
#endif

size_t max_zstd_slots(uint64_t memory_limit_bytes) noexcept {
    const size_t hw_slots = std::clamp(utility::threading::effective_hardware_concurrency(), 2uz, 64uz);
    if (memory_limit_bytes == 0) {
        return hw_slots;
    }
    if (memory_limit_bytes < SMALL_MEMORY_LIMIT_THRESHOLD) {
        return 1;
    }
    const uint64_t budget_slots = memory_limit_bytes / BYTES_PER_ZSTD_SLOT_BUDGET;
    return static_cast<size_t>(std::clamp<uint64_t>(budget_slots, 2, static_cast<uint64_t>(hw_slots)));
}

struct ZstdSlot {
    ZSTD_CCtx* cctx = nullptr;
    ZSTD_DCtx* dctx = nullptr;
    std::unique_ptr<std::byte[]> scratch;
    size_t scratch_size = 0;

    ZstdSlot() = default;

    ~ZstdSlot() noexcept {
        if (this->cctx != nullptr) {
            ZSTD_freeCCtx(this->cctx);
        }
        if (this->dctx != nullptr) {
            ZSTD_freeDCtx(this->dctx);
        }
    }

    ZSTD_CCtx* ensure_cctx() noexcept {
        if (this->cctx == nullptr) {
            this->cctx = ZSTD_createCCtx();
            if (this->cctx != nullptr) {
                ZSTD_CCtx_setParameter(this->cctx, ZSTD_c_compressionLevel, ZSTD_SCRATCH_LEVEL);
                ZSTD_CCtx_setParameter(this->cctx, ZSTD_c_checksumFlag, 0);
            }
        }
        return this->cctx;
    }

    ZSTD_DCtx* ensure_dctx() noexcept {
        if (this->dctx == nullptr) {
            this->dctx = ZSTD_createDCtx();
        }
        return this->dctx;
    }

    std::byte* acquire_retained_scratch(size_t needed) {
        if (this->scratch_size < needed) {
            this->scratch.reset();
            this->scratch_size = 0;
            this->scratch = std::make_unique_for_overwrite<std::byte[]>(needed);
            this->scratch_size = needed;
        }
        return this->scratch.get();
    }

    ZstdSlot(const ZstdSlot&) = delete;
    ZstdSlot& operator=(const ZstdSlot&) = delete;
};

class ScopedZstdSlot;

class ZstdSlotPool {
public:
    explicit ZstdSlotPool(size_t max_slots) : max_slots_(std::max(max_slots, 1uz)) {
        this->idle_slots_.reserve(this->max_slots_);
    }

    ScopedZstdSlot acquire();

    void release(std::unique_ptr<ZstdSlot> slot) noexcept {
        if (!slot) {
            return;
        }
        {
            std::lock_guard lock(this->mutex_);
            this->idle_slots_.push_back(std::move(slot));
        }
        this->cv_.notify_one();
    }

private:
    size_t max_slots_ = 1;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::unique_ptr<ZstdSlot>> idle_slots_;
    size_t created_slots_ = 0;
};

class ScopedZstdSlot {
public:
    ScopedZstdSlot() noexcept = default;
    ScopedZstdSlot(ZstdSlotPool* pool, std::unique_ptr<ZstdSlot> slot) noexcept
        : pool_(pool), slot_(std::move(slot)) {}

    ~ScopedZstdSlot() noexcept { this->release(); }

    ScopedZstdSlot(ScopedZstdSlot&& other) noexcept
        : pool_(std::exchange(other.pool_, nullptr)), slot_(std::move(other.slot_)) {}

    ScopedZstdSlot& operator=(ScopedZstdSlot&& other) noexcept {
        if (this != &other) {
            this->release();
            this->pool_ = std::exchange(other.pool_, nullptr);
            this->slot_ = std::move(other.slot_);
        }
        return *this;
    }

    ScopedZstdSlot(const ScopedZstdSlot&) = delete;
    ScopedZstdSlot& operator=(const ScopedZstdSlot&) = delete;

    ZstdSlot* operator->() const noexcept { return this->slot_.get(); }
    ZstdSlot& operator*() const noexcept { return *this->slot_; }
    explicit operator bool() const noexcept { return this->slot_ != nullptr; }

    void release() noexcept {
        if (this->slot_ && this->pool_ != nullptr) {
            this->pool_->release(std::move(this->slot_));
        }
        this->pool_ = nullptr;
        this->slot_.reset();
    }

private:
    ZstdSlotPool* pool_ = nullptr;
    std::unique_ptr<ZstdSlot> slot_;
};

ScopedZstdSlot ZstdSlotPool::acquire() {
    std::unique_lock lock(this->mutex_);
    while (true) {
        if (!this->idle_slots_.empty()) {
            auto slot = std::move(this->idle_slots_.back());
            this->idle_slots_.pop_back();
            return ScopedZstdSlot(this, std::move(slot));
        }
        if (this->created_slots_ < this->max_slots_) {
            ++this->created_slots_;
            lock.unlock();
            try {
                return ScopedZstdSlot(this, std::make_unique<ZstdSlot>());
            } catch (...) {
                lock.lock();
                --this->created_slots_;
                lock.unlock();
                this->cv_.notify_one();
                throw;
            }
        }
        this->cv_.wait(lock, [&] {
            return !this->idle_slots_.empty() || this->created_slots_ < this->max_slots_;
        });
    }
}

std::filesystem::path normalize_base_dir(std::filesystem::path dir) {
    if (dir.empty()) {
        dir = std::filesystem::temp_directory_path();
    }
    dir = dir.lexically_normal();
    while (dir.filename().empty() && dir.has_parent_path() && dir != dir.root_path()) {
        dir = dir.parent_path();
    }
    return dir;
}

export struct DiskExtent {
    uint64_t offset = std::numeric_limits<uint64_t>::max();
    uint32_t stored_bytes = 0;
    uint32_t raw_bytes = 0;
    bool compressed = false;

    bool valid() const noexcept {
        return this->offset != std::numeric_limits<uint64_t>::max() && this->stored_bytes > 0;
    }
};

export class ScratchStore {
public:
    explicit ScratchStore(
        std::filesystem::path directory = {},
        bool enable_compression = true,
        uint64_t memory_limit_bytes = 0
    )
        : base_dir_(normalize_base_dir(std::move(directory))),
          session_dir_(this->base_dir_ / unique_session_dirname()),
          enable_compression_(enable_compression),
          zstd_pool_(enable_compression ? max_zstd_slots(memory_limit_bytes) : 1) {
        std::error_code ec;
        this->base_existed_before_ = std::filesystem::exists(this->base_dir_, ec);
    }

    ~ScratchStore() noexcept {
        // Close OS file handles first so Windows releases all directory/file locks before cleanup.
#if defined(_WIN32)
        if (this->handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(this->handle_);
            this->handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (this->fd_ >= 0) {
            ::close(this->fd_);
            this->fd_ = -1;
        }
#endif
        {
            std::lock_guard lock(this->alloc_mutex_);
            this->free_by_offset_.clear();
            this->free_by_size_.clear();
        }
        try {
            std::error_code ec;
            if (this->session_dir_created_ && !retry_remove_dir(this->session_dir_, true, ec)) {
                utility::logger().warn(
                    "Failed to remove temporary cache directory \"", this->session_dir_.string(),
                    "\": ", ec ? ec.message() : "directory still exists"
                );
            }
            if (this->base_dir_created_ && !retry_remove_dir(this->base_dir_, false, ec)) {
                utility::logger().warn(
                    "Failed to remove temporary cache directory \"", this->base_dir_.string(),
                    "\": ", ec ? ec.message() : "directory still exists"
                );
            }
        } catch (...) {
            // Keep noexcept destructor contract.
        }
    }

    ScratchStore(const ScratchStore&) = delete;
    ScratchStore& operator=(const ScratchStore&) = delete;

    const std::filesystem::path& directory() const noexcept { return this->session_dir_; }

    DiskExtent write_page(std::span<const std::byte> raw_page, DiskExtent reusable = {}) {
        if (raw_page.empty()) {
            if (reusable.valid()) {
                this->free_extent(reusable);
            }
            return {};
        }
        if (raw_page.size() > std::numeric_limits<uint32_t>::max()) {
            throw std::invalid_argument("ScratchStore page size exceeds 32-bit extent capacity");
        }

        std::span<const std::byte> payload = raw_page;
        bool compressed = false;
        std::unique_ptr<std::byte[]> jumbo_scratch;
        ScopedZstdSlot zstd_slot;

        if (this->enable_compression_ && raw_page.size() >= COMPRESSION_MIN_BYTES) {
            zstd_slot = this->zstd_pool_.acquire();
            if (ZSTD_CCtx* cctx = zstd_slot->ensure_cctx(); cctx != nullptr) {
                const size_t bound = ZSTD_compressBound(raw_page.size());
                std::byte* dst_buf = nullptr;
                size_t dst_cap = 0;
                if (bound <= MAX_RETAINED_SLOT_SCRATCH_BYTES) {
                    dst_buf = zstd_slot->acquire_retained_scratch(bound);
                    dst_cap = zstd_slot->scratch_size;
                } else {
                    jumbo_scratch = std::make_unique_for_overwrite<std::byte[]>(bound);
                    dst_buf = jumbo_scratch.get();
                    dst_cap = bound;
                }
                const size_t csize = ZSTD_compress2(cctx, dst_buf, dst_cap, raw_page.data(), raw_page.size());
                if (!ZSTD_isError(csize) && csize > 0 && csize * 100 <= raw_page.size() * 85) {
                    payload = std::span<const std::byte>(dst_buf, csize);
                    compressed = true;
                    if (jumbo_scratch) {
                        zstd_slot.release();
                    }
                } else {
                    jumbo_scratch.reset();
                    zstd_slot.release();
                }
            } else {
                zstd_slot.release();
            }
        }

        this->ensure_open();

        const uint64_t needed_slot = static_cast<uint64_t>(align_up(payload.size(), EXTENT_ALIGNMENT));
        uint64_t write_offset = std::numeric_limits<uint64_t>::max();
        bool reused_in_place = false;

        if (reusable.valid()) {
            const uint64_t old_slot =
                static_cast<uint64_t>(align_up(static_cast<size_t>(reusable.stored_bytes), EXTENT_ALIGNMENT));
            if (old_slot == needed_slot) {
                write_offset = reusable.offset;
                reused_in_place = true;
            }
        }
        if (!reused_in_place) {
            write_offset = this->allocate_slot(needed_slot);
        }

        try {
            this->transfer_all<true>(write_offset, payload.data(), payload.size());
        } catch (...) {
            if (!reused_in_place) {
                this->free_slot(write_offset, needed_slot);
            }
            throw;
        }

        if (!reused_in_place && reusable.valid()) {
            const uint64_t old_slot =
                static_cast<uint64_t>(align_up(static_cast<size_t>(reusable.stored_bytes), EXTENT_ALIGNMENT));
            this->free_slot(reusable.offset, old_slot);
        }

        this->total_bytes_written_.fetch_add(static_cast<uint64_t>(payload.size()), std::memory_order_relaxed);
        return DiskExtent {
            .offset = write_offset,
            .stored_bytes = static_cast<uint32_t>(payload.size()),
            .raw_bytes = static_cast<uint32_t>(raw_page.size()),
            .compressed = compressed
        };
    }

    void read_page(const DiskExtent& extent, std::span<std::byte> target_raw_page) const {
        if (!extent.valid()) {
            throw std::invalid_argument("Cannot read invalid DiskExtent");
        }
        if (target_raw_page.size() != extent.raw_bytes) {
            throw std::invalid_argument("Target buffer size does not match DiskExtent raw_bytes");
        }
        if (!this->file_opened_.load(std::memory_order_acquire)) {
            throw std::runtime_error("ScratchStore backing file is not open");
        }

        if (!extent.compressed) {
            this->transfer_all<false>(extent.offset, target_raw_page.data(), target_raw_page.size());
            this->total_bytes_read_.fetch_add(extent.stored_bytes, std::memory_order_relaxed);
            return;
        }

        ScopedZstdSlot zstd_slot = this->zstd_pool_.acquire();
        ZSTD_DCtx* dctx = zstd_slot->ensure_dctx();
        if (dctx == nullptr) {
            throw std::bad_alloc();
        }
        std::unique_ptr<std::byte[]> jumbo_scratch;
        std::byte* comp_buf = nullptr;
        if (extent.stored_bytes <= MAX_RETAINED_SLOT_SCRATCH_BYTES) {
            comp_buf = zstd_slot->acquire_retained_scratch(extent.stored_bytes);
        } else {
            jumbo_scratch = std::make_unique_for_overwrite<std::byte[]>(extent.stored_bytes);
            comp_buf = jumbo_scratch.get();
        }
        this->transfer_all<false>(extent.offset, comp_buf, extent.stored_bytes);
        this->total_bytes_read_.fetch_add(extent.stored_bytes, std::memory_order_relaxed);

        const size_t dsize = ZSTD_decompressDCtx(
            dctx, target_raw_page.data(), target_raw_page.size(), comp_buf, extent.stored_bytes
        );
        if (ZSTD_isError(dsize) || dsize != target_raw_page.size()) {
            throw std::runtime_error(
                std::string("ScratchStore Zstd decompression failed: ") +
                (ZSTD_isError(dsize) ? ZSTD_getErrorName(dsize) : "size mismatch")
            );
        }
    }

    void free_extent(DiskExtent extent) noexcept {
        if (!extent.valid()) {
            return;
        }
        const uint64_t slot_bytes =
            static_cast<uint64_t>(align_up(static_cast<size_t>(extent.stored_bytes), EXTENT_ALIGNMENT));
        this->free_slot(extent.offset, slot_bytes);
    }

    uint64_t allocated_disk_bytes() const noexcept { return this->allocated_bytes_.load(std::memory_order_relaxed); }

    uint64_t total_bytes_written() const noexcept {
        return this->total_bytes_written_.load(std::memory_order_relaxed);
    }

    uint64_t total_bytes_read() const noexcept { return this->total_bytes_read_.load(std::memory_order_relaxed); }

    bool has_backing_file() const noexcept { return this->file_opened_.load(std::memory_order_acquire); }

private:
    void ensure_open() {
        if (this->file_opened_.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard lock(this->file_open_mutex_);
        if (this->file_opened_.load(std::memory_order_relaxed)) {
            return;
        }

        std::error_code dir_ec;
        std::filesystem::create_directories(this->session_dir_, dir_ec);
        if (dir_ec && !std::filesystem::is_directory(this->session_dir_)) {
            throw std::system_error(dir_ec, "Cannot create scratch cache directory: " + this->session_dir_.string());
        }
        this->session_dir_created_ = true;
        this->base_dir_created_ = !this->base_existed_before_;

        const std::filesystem::path file_path = this->session_dir_ / unique_scratch_filename();
#if defined(_WIN32)
        HANDLE h = CreateFileW(
            file_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr
        );
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            throw std::system_error(
                static_cast<int32_t>(err), std::system_category(),
                "Cannot create scratch backing file: " + file_path.string()
            );
        }
        this->handle_ = h;
#else
        const int new_fd = ::open(file_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
        if (new_fd < 0) {
            throw std::system_error(
                errno, std::generic_category(), "Cannot create scratch backing file: " + file_path.string()
            );
        }
        ::unlink(file_path.c_str());
        this->fd_ = new_fd;
#endif
        this->file_opened_.store(true, std::memory_order_release);
    }

    void erase_size_entry_locked(uint64_t size, uint64_t offset) {
        const auto [begin, end] = this->free_by_size_.equal_range(size);
        for (auto it = begin; it != end; ++it) {
            if (it->second == offset) {
                this->free_by_size_.erase(it);
                return;
            }
        }
    }

    void insert_free_range_locked(uint64_t offset, uint64_t size) {
        if (size == 0) {
            return;
        }
        if (const auto right_it = this->free_by_offset_.find(offset + size); right_it != this->free_by_offset_.end()) {
            const uint64_t right_offset = right_it->first;
            const uint64_t right_size = right_it->second;
            this->erase_size_entry_locked(right_size, right_offset);
            this->free_by_offset_.erase(right_it);
            size += right_size;
        }
        const auto next_it = this->free_by_offset_.lower_bound(offset);
        if (next_it != this->free_by_offset_.begin()) {
            const auto left_it = std::prev(next_it);
            if (left_it->first + left_it->second == offset) {
                const uint64_t left_offset = left_it->first;
                const uint64_t left_size = left_it->second;
                this->erase_size_entry_locked(left_size, left_offset);
                this->free_by_offset_.erase(left_it);
                offset = left_offset;
                size += left_size;
            }
        }
        auto [off_it, inserted] = this->free_by_offset_.emplace(offset, size);
        if (inserted) {
            try {
                this->free_by_size_.emplace(size, offset);
            } catch (...) {
                this->free_by_offset_.erase(off_it);
                throw;
            }
        }
    }

    std::optional<uint64_t> pop_fit_locked(uint64_t slot_bytes) {
        const auto fit_it = this->free_by_size_.lower_bound(slot_bytes);
        if (fit_it == this->free_by_size_.end()) {
            return std::nullopt;
        }
        const uint64_t block_size = fit_it->first;
        const uint64_t block_offset = fit_it->second;
        this->free_by_size_.erase(fit_it);
        this->free_by_offset_.erase(block_offset);

        if (block_size > slot_bytes) {
            const uint64_t rem_offset = block_offset + slot_bytes;
            const uint64_t rem_size = block_size - slot_bytes;
            auto [off_it, inserted] = this->free_by_offset_.emplace(rem_offset, rem_size);
            if (inserted) {
                try {
                    this->free_by_size_.emplace(rem_size, rem_offset);
                } catch (...) {
                    this->free_by_offset_.erase(off_it);
                    throw;
                }
            }
        }
        return block_offset;
    }

    void reserve_disk_space(uint64_t needed_bytes) {
        auto try_consume = [&]() noexcept -> bool {
            uint64_t budget = this->space_budget_remaining_.load(std::memory_order_acquire);
            while (budget >= needed_bytes) {
                if (this->space_budget_remaining_.compare_exchange_weak(
                        budget, budget - needed_bytes, std::memory_order_acq_rel, std::memory_order_acquire
                    )) {
                    return true;
                }
            }
            return false;
        };
        if (try_consume()) {
            return;
        }
        std::lock_guard lock(this->space_mutex_);
        if (try_consume()) {
            return;
        }

        std::error_code ec;
        const auto space_info = std::filesystem::space(this->session_dir_, ec);
        if (!ec) {
            const uint64_t avail = static_cast<uint64_t>(space_info.available);
            if (avail < needed_bytes) {
                throw std::runtime_error(
                    "Insufficient disk space in scratch directory: " + this->session_dir_.string()
                );
            }
            const uint64_t grant =
                std::min<uint64_t>(avail, std::max<uint64_t>(SPACE_RECHECK_INTERVAL, needed_bytes));
            this->space_budget_remaining_.store(grant - needed_bytes, std::memory_order_release);
        } else {
            const uint64_t grant = std::max<uint64_t>(SPACE_RECHECK_INTERVAL, needed_bytes);
            this->space_budget_remaining_.store(grant - needed_bytes, std::memory_order_release);
        }
    }

    uint64_t allocate_slot(uint64_t slot_bytes) {
        {
            std::lock_guard lock(this->alloc_mutex_);
            if (const auto offset = this->pop_fit_locked(slot_bytes)) {
                this->allocated_bytes_.fetch_add(slot_bytes, std::memory_order_relaxed);
                return *offset;
            }
        }
        this->reserve_disk_space(slot_bytes);
        const uint64_t offset = this->next_file_offset_.fetch_add(slot_bytes, std::memory_order_relaxed);
        this->allocated_bytes_.fetch_add(slot_bytes, std::memory_order_relaxed);
        return offset;
    }

    void free_slot(uint64_t offset, uint64_t slot_bytes) noexcept {
        if (slot_bytes == 0) {
            return;
        }
        {
            std::lock_guard lock(this->alloc_mutex_);
            try {
                this->insert_free_range_locked(offset, slot_bytes);
            } catch (...) {
                // Keep noexcept guarantee; leaked free-list entry only forfeits reuse until store closes.
            }
        }
        atomic_saturating_sub(this->allocated_bytes_, slot_bytes);
    }

    template<bool Write>
    void transfer_all(
        uint64_t offset, std::conditional_t<Write, const std::byte*, std::byte*> ptr, size_t remaining
    ) const {
        uint64_t pos = offset;
#if defined(_WIN32)
        const HANDLE ev = thread_local_io_event();
        while (remaining > 0) {
            const auto chunk = static_cast<DWORD>(std::min(remaining, MAX_IO_CHUNK_BYTES));
            ResetEvent(ev);
            OVERLAPPED ov {};
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            ov.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(ev) | static_cast<uintptr_t>(1));

            BOOL ok = FALSE;
            if constexpr (Write) {
                ok = WriteFile(this->handle_, ptr, chunk, nullptr, &ov);
            } else {
                ok = ReadFile(this->handle_, ptr, chunk, nullptr, &ov);
            }
            if (!ok) {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    throw std::system_error(
                        static_cast<int32_t>(err), std::system_category(),
                        Write ? "ScratchStore WriteFile failed" : "ScratchStore ReadFile failed"
                    );
                }
            }
            DWORD transferred = 0;
            if (!GetOverlappedResult(this->handle_, &ov, &transferred, TRUE)) {
                const DWORD err = GetLastError();
                throw std::system_error(
                    static_cast<int32_t>(err), std::system_category(),
                    Write ? "ScratchStore GetOverlappedResult(write) failed"
                          : "ScratchStore GetOverlappedResult(read) failed"
                );
            }
            if (transferred == 0) {
                throw std::runtime_error(
                    Write ? "ScratchStore WriteFile transferred zero bytes"
                          : "Unexpected EOF reading from ScratchStore"
                );
            }
            ptr += transferred;
            pos += transferred;
            remaining -= transferred;
        }
#else
        while (remaining > 0) {
            const size_t chunk = std::min(remaining, MAX_IO_CHUNK_BYTES);
            ssize_t count = 0;
            if constexpr (Write) {
                count = ::pwrite(this->fd_, ptr, chunk, static_cast<off_t>(pos));
            } else {
                count = ::pread(this->fd_, ptr, chunk, static_cast<off_t>(pos));
            }
            if (count < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::system_error(
                    errno, std::generic_category(), Write ? "ScratchStore pwrite failed" : "ScratchStore pread failed"
                );
            }
            if (count == 0) {
                throw std::runtime_error(
                    Write ? "ScratchStore pwrite transferred zero bytes" : "Unexpected EOF reading from ScratchStore"
                );
            }
            const auto n = static_cast<size_t>(count);
            ptr += n;
            pos += n;
            remaining -= n;
        }
#endif
    }

    std::filesystem::path base_dir_;
    std::filesystem::path session_dir_;
    bool base_existed_before_ = true;
    bool base_dir_created_ = false;
    bool session_dir_created_ = false;
    bool enable_compression_ = true;

    std::mutex file_open_mutex_;
    std::atomic<bool> file_opened_ { false };
#if defined(_WIN32)
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif

    std::mutex alloc_mutex_;
    std::map<uint64_t, uint64_t> free_by_offset_;
    std::multimap<uint64_t, uint64_t> free_by_size_;
    std::atomic<uint64_t> next_file_offset_ { 0 };

    std::mutex space_mutex_;
    std::atomic<uint64_t> space_budget_remaining_ { 0 };

    std::atomic<uint64_t> allocated_bytes_ { 0 };
    std::atomic<uint64_t> total_bytes_written_ { 0 };
    mutable std::atomic<uint64_t> total_bytes_read_ { 0 };

    mutable ZstdSlotPool zstd_pool_;
};

} // namespace splat_transform::storage
