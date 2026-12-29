#pragma once
#include <io/file.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace splat_transform::io {
bool is_archive_metadata(const std::string& entry, std::string_view format);

// The input span remains alive for the duration of a buffer-backed archive reader.
class ZipArchive {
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
        friend class ZipArchive;
        struct Impl;
        explicit EntryStream(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> impl_;
    };

    explicit ZipArchive(std::span<const std::byte> bytes);
    explicit ZipArchive(const std::filesystem::path& path);
    ~ZipArchive();
    ZipArchive(ZipArchive&&) noexcept;
    ZipArchive& operator=(ZipArchive&&) noexcept;
    ZipArchive(const ZipArchive&) = delete;
    ZipArchive& operator=(const ZipArchive&) = delete;

    std::vector<std::string> entries() const;
    Bytes read(const std::string& name) const;
    EntryStream open_entry(const std::string& name) const;
    void extract_to(const std::string& name, const std::filesystem::path& destination) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// File-backed uncompressed (ZIP_CM_STORE) ZIP/ZIP64 writer powered by libzip.
// Entries are staged to ScratchStore temp files to keep RAM O(1) across writers,
// and committed atomically on finish() (or discarded without leaving partial output on error).
class ZipStreamWriter {
public:
    explicit ZipStreamWriter(const std::filesystem::path& path);
    ~ZipStreamWriter() noexcept;
    ZipStreamWriter(ZipStreamWriter&&) noexcept;
    ZipStreamWriter& operator=(ZipStreamWriter&&) noexcept;
    ZipStreamWriter(const ZipStreamWriter&) = delete;
    ZipStreamWriter& operator=(const ZipStreamWriter&) = delete;

    void add_entry(std::string_view name, std::span<const std::byte> bytes);
    void finish();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace splat_transform::io
