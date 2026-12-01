#pragma once
#include <io/file.h>
#include <io/json.h>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace splat_transform::io {
// Resource paths are relative to metadata, including within ZIP archives.
class Resources {
public:
    Resources(const std::filesystem::path& path, std::span<const std::byte> bytes, const std::string& format);
    ~Resources();
    std::string resolve(const std::string& name) const;
    Bytes read(const std::string& name) const;
    Json meta;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace splat_transform::io
