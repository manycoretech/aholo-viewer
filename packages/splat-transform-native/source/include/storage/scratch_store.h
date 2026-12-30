#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace splat_transform::storage {

struct DiskExtent {
    uint64_t offset = UINT64_MAX;
    uint32_t stored_bytes = 0;
    uint32_t raw_bytes = 0;
    bool compressed = false;

    bool valid() const noexcept { return this->offset != UINT64_MAX && this->stored_bytes > 0; }
};

class ScratchStore {
public:
    explicit ScratchStore(
        std::filesystem::path directory = {},
        bool enable_compression = true,
        uint64_t memory_limit_bytes = 0
    );
    ~ScratchStore() noexcept;

    ScratchStore(const ScratchStore&) = delete;
    ScratchStore& operator=(const ScratchStore&) = delete;

    const std::filesystem::path& directory() const noexcept;
    DiskExtent write_page(std::span<const std::byte> raw_page, DiskExtent reusable = {});
    void read_page(const DiskExtent& extent, std::span<std::byte> target_raw_page) const;
    void free_extent(DiskExtent extent) noexcept;

    uint64_t allocated_disk_bytes() const noexcept;
    uint64_t total_bytes_written() const noexcept;
    uint64_t total_bytes_read() const noexcept;
    bool has_backing_file() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace splat_transform::storage
