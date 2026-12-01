#pragma once
#include <io/file.h>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace splat_transform::io {
bool is_archive_metadata(const std::string& entry, std::string_view format);

// The input span remains alive for the duration of this archive reader.
class ZipArchive {
public:
    explicit ZipArchive(std::span<const std::byte> bytes);
    ~ZipArchive();
    ZipArchive(ZipArchive&&) noexcept;
    ZipArchive& operator=(ZipArchive&&) noexcept;
    ZipArchive(const ZipArchive&) = delete;
    ZipArchive& operator=(const ZipArchive&) = delete;

    std::vector<std::string> entries() const;
    Bytes read(const std::string& name) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace splat_transform::io
