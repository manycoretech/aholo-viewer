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
    class EntryStream {
    public:
        ~EntryStream();
        EntryStream(EntryStream&&) noexcept;
        EntryStream& operator=(EntryStream&&) noexcept;
        EntryStream(const EntryStream&) = delete;
        EntryStream& operator=(const EntryStream&) = delete;

        size_t size() const noexcept;
        void skip(size_t count);
        void read_exact(std::span<std::byte> target);

    private:
        friend class Resources;
        struct Impl;
        explicit EntryStream(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> impl_;
    };

    Resources(const std::filesystem::path& path, const std::string& format);
    ~Resources();
    bool is_archive() const noexcept;
    std::string resolve(const std::string& name) const;
    Bytes read(const std::string& name) const;
    EntryStream open_archive_entry(const std::string& name) const;
    void extract_to(const std::string& name, const std::filesystem::path& destination) const;
    Json meta;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace splat_transform::io
