#include "zip_archive.h"
#include "file_stream.h"
#include <storage/tiered_cache.h>
#include <utility/string.h>
#include <zip.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace splat_transform::io {
namespace {
zip_source_t* create_file_zip_source(const std::filesystem::path& path, zip_error_t* error) {
#if defined(_WIN32)
    return zip_source_win32w_create(path.c_str(), 0, -1, error);
#else
    return zip_source_file_create(path.c_str(), 0, -1, error);
#endif
}

zip_t* open_zip_source(zip_source_t* source, int flags, zip_error_t& error) {
    if (!source) {
        throw std::runtime_error(zip_error_strerror(&error));
    }
    auto* archive = zip_open_from_source(source, flags, &error);
    if (!archive) {
        zip_source_free(source);
        throw std::runtime_error(zip_error_strerror(&error));
    }
    return archive;
}

void add_stored_entry(zip_t* archive, std::string_view name, zip_source_t* source) {
    if (!source) {
        throw std::runtime_error(zip_strerror(archive));
    }
    const std::string entry_name(name);
    const zip_int64_t index =
        zip_file_add(archive, entry_name.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8);
    if (index < 0) {
        zip_source_free(source);
        throw std::runtime_error(zip_strerror(archive));
    }
    if (zip_set_file_compression(archive, static_cast<zip_uint64_t>(index), ZIP_CM_STORE, 0) != 0) {
        throw std::runtime_error(zip_strerror(archive));
    }
}
} // namespace

bool is_archive_metadata(const std::string& entry, std::string_view format) {
    const auto lower = utility::lower(entry);
    if (lower.starts_with("__macosx/") || lower.starts_with("__macosx\\") ||
        lower.find("/__macosx/") != std::string::npos || lower.find("\\__macosx\\") != std::string::npos) {
        return false;
    }
    const auto slash = lower.find_last_of("/\\");
    const auto filename = std::string_view(lower).substr(slash == std::string::npos ? 0 : slash + 1);
    if (format == ".sog") {
        return filename == "meta.json";
    }
    return !filename.starts_with("._") && filename.size() > format.size() && filename.ends_with(format);
}

struct ZipArchive::EntryStream::Impl {
    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file { nullptr, zip_fclose };
    std::string name;
    size_t size = 0;
};

ZipArchive::EntryStream::EntryStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ZipArchive::EntryStream::~EntryStream() = default;
ZipArchive::EntryStream::EntryStream(EntryStream&&) noexcept = default;
ZipArchive::EntryStream& ZipArchive::EntryStream::operator=(EntryStream&&) noexcept = default;

size_t ZipArchive::EntryStream::size() const noexcept { return this->impl_->size; }

void ZipArchive::EntryStream::skip(size_t count) {
    if (count == 0) {
        return;
    }
    if (zip_file_is_seekable(this->impl_->file.get()) == 1 &&
        zip_fseek(this->impl_->file.get(), static_cast<zip_int64_t>(count), SEEK_CUR) == 0) {
        return;
    }
    Bytes discard(std::min<size_t>(count, 1024 * 1024));
    while (count > 0) {
        const size_t want = std::min(count, discard.size());
        this->read_exact(std::span(discard).first(want));
        count -= want;
    }
}

void ZipArchive::EntryStream::read_exact(std::span<std::byte> target) {
    size_t done = 0;
    while (done < target.size()) {
        const auto got = zip_fread(this->impl_->file.get(), target.data() + done, target.size() - done);
        if (got <= 0) {
            throw std::runtime_error("Truncated ZIP entry: " + this->impl_->name);
        }
        done += static_cast<size_t>(got);
    }
}

struct ZipArchive::Impl {
    std::unique_ptr<zip_t, decltype(&zip_discard)> archive { nullptr, zip_discard };
};

ZipArchive::ZipArchive(std::span<const std::byte> bytes) : impl_(std::make_unique<Impl>()) {
    zip_error_t error;
    zip_error_init(&error);
    auto guard = std::unique_ptr<zip_error_t, decltype(&zip_error_fini)>(&error, zip_error_fini);
    this->impl_->archive.reset(
        open_zip_source(zip_source_buffer_create(bytes.data(), bytes.size(), 0, &error), ZIP_RDONLY, error)
    );
}

ZipArchive::ZipArchive(const std::filesystem::path& path) : impl_(std::make_unique<Impl>()) {
    zip_error_t error;
    zip_error_init(&error);
    auto guard = std::unique_ptr<zip_error_t, decltype(&zip_error_fini)>(&error, zip_error_fini);
    this->impl_->archive.reset(open_zip_source(create_file_zip_source(path, &error), ZIP_RDONLY, error));
}

ZipArchive::~ZipArchive() = default;
ZipArchive::ZipArchive(ZipArchive&&) noexcept = default;
ZipArchive& ZipArchive::operator=(ZipArchive&&) noexcept = default;

std::vector<std::string> ZipArchive::entries() const {
    std::vector<std::string> result;
    const auto count = zip_get_num_entries(this->impl_->archive.get(), 0);
    if (count < 0) {
        throw std::runtime_error(zip_strerror(this->impl_->archive.get()));
    }
    for (zip_uint64_t i = 0; i < static_cast<uint64_t>(count); ++i) {
        const char* name = zip_get_name(this->impl_->archive.get(), i, 0);
        if (!name) {
            throw std::runtime_error(zip_strerror(this->impl_->archive.get()));
        }
        const std::string value(name);
        if (!value.empty() && value.back() != '/' && value.back() != '\\') {
            result.push_back(value);
        }
    }
    return result;
}

ZipArchive::EntryStream ZipArchive::open_entry(const std::string& name) const {
    zip_stat_t stat;
    if (zip_stat(this->impl_->archive.get(), name.c_str(), 0, &stat) != 0 ||
        stat.size > std::numeric_limits<size_t>::max()) {
        throw std::runtime_error("Cannot read ZIP entry: " + name);
    }
    auto file = std::unique_ptr<zip_file_t, decltype(&zip_fclose)>(
        zip_fopen(this->impl_->archive.get(), name.c_str(), 0), zip_fclose
    );
    if (!file) {
        throw std::runtime_error(zip_strerror(this->impl_->archive.get()));
    }
    auto impl = std::make_unique<EntryStream::Impl>();
    impl->file = std::move(file);
    impl->name = name;
    impl->size = static_cast<size_t>(stat.size);
    return EntryStream(std::move(impl));
}

Bytes ZipArchive::read(const std::string& name) const {
    auto entry = this->open_entry(name);
    Bytes output(entry.size());
    entry.read_exact(output);
    return output;
}

void ZipArchive::extract_to(const std::string& name, const std::filesystem::path& destination) const {
    auto entry = this->open_entry(name);
    FileStream output(destination, FileStream::Access::Write);
    Bytes chunk(std::min<size_t>(entry.size(), 1024 * 1024));
    for (size_t remaining = entry.size(); remaining > 0;) {
        auto slice = std::span(chunk).first(std::min(chunk.size(), remaining));
        entry.read_exact(slice);
        output.write(slice);
        remaining -= slice.size();
    }
    output.close();
}

struct ZipStreamWriter::Impl {
    zip_t* archive = nullptr;
    std::filesystem::path stage_dir;
    bool created_stage_dir = false;
    std::vector<std::filesystem::path> staged_files;
    bool finished = false;

    void cleanup_staged() noexcept {
        std::error_code ec;
        for (const auto& staged : this->staged_files) {
            ec.clear();
            std::filesystem::remove(staged, ec);
        }
        this->staged_files.clear();
        if (this->created_stage_dir) {
            ec.clear();
            std::filesystem::remove(this->stage_dir, ec);
            this->created_stage_dir = false;
        }
    }

    ~Impl() noexcept {
        if (this->archive) {
            zip_discard(this->archive);
            this->archive = nullptr;
        }
        this->cleanup_staged();
    }
};

ZipStreamWriter::ZipStreamWriter(const std::filesystem::path& path) : impl_(std::make_unique<Impl>()) {
    zip_error_t error;
    zip_error_init(&error);
    auto guard = std::unique_ptr<zip_error_t, decltype(&zip_error_fini)>(&error, zip_error_fini);
    this->impl_->archive =
        open_zip_source(create_file_zip_source(path, &error), ZIP_CREATE | ZIP_TRUNCATE, error);
}

ZipStreamWriter::~ZipStreamWriter() noexcept = default;
ZipStreamWriter::ZipStreamWriter(ZipStreamWriter&&) noexcept = default;
ZipStreamWriter& ZipStreamWriter::operator=(ZipStreamWriter&&) noexcept = default;

void ZipStreamWriter::add_entry(std::string_view name, std::span<const std::byte> bytes) {
    if (this->impl_->finished || !this->impl_->archive) {
        throw std::runtime_error("ZIP archive is already finalized");
    }
    if (this->impl_->stage_dir.empty()) {
        const auto cache = storage::TieredCache::current();
        this->impl_->stage_dir = cache ? cache->scratch().directory() : std::filesystem::temp_directory_path();
        std::error_code ec;
        if (!std::filesystem::exists(this->impl_->stage_dir, ec)) {
            std::filesystem::create_directories(this->impl_->stage_dir);
            this->impl_->created_stage_dir = true;
        }
    }
    static std::atomic<uint64_t> counter { 0 };
    const auto staged_path =
        this->impl_->stage_dir /
        ("zip-stage-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + ".bin");
    write_bytes(staged_path, bytes);
    this->impl_->staged_files.push_back(staged_path);

    zip_error_t error;
    zip_error_init(&error);
    auto guard = std::unique_ptr<zip_error_t, decltype(&zip_error_fini)>(&error, zip_error_fini);
    auto* entry_source = create_file_zip_source(staged_path, &error);
    if (!entry_source) {
        throw std::runtime_error(zip_error_strerror(&error));
    }
    add_stored_entry(this->impl_->archive, name, entry_source);
}

void ZipStreamWriter::finish() {
    if (this->impl_->finished) {
        return;
    }
    this->impl_->finished = true;
    auto* archive = std::exchange(this->impl_->archive, nullptr);
    if (archive && zip_close(archive) != 0) {
        const std::string message = zip_strerror(archive);
        zip_discard(archive);
        this->impl_->cleanup_staged();
        throw std::runtime_error(message);
    }
    this->impl_->cleanup_staged();
}

Bytes zip(const Archive& files) {
    zip_error_t error;
    zip_error_init(&error);
    auto err_guard = std::unique_ptr<zip_error_t, decltype(&zip_error_fini)>(&error, zip_error_fini);

    auto* buffer_source = zip_source_buffer_create(nullptr, 0, 0, &error);
    if (!buffer_source) {
        throw std::runtime_error(zip_error_strerror(&error));
    }
    auto source_guard = std::unique_ptr<zip_source_t, decltype(&zip_source_free)>(buffer_source, zip_source_free);

    zip_source_keep(buffer_source);
    auto* archive = open_zip_source(buffer_source, ZIP_CREATE | ZIP_TRUNCATE, error);
    auto archive_guard = std::unique_ptr<zip_t, decltype(&zip_discard)>(archive, zip_discard);
    for (const auto& [name, bytes] : files) {
        add_stored_entry(archive, name, zip_source_buffer(archive, bytes.data(), bytes.size(), 0));
    }
    archive_guard.release();
    if (zip_close(archive) != 0) {
        const std::string message = zip_strerror(archive);
        zip_discard(archive);
        throw std::runtime_error(message);
    }

    zip_stat_t stat;
    zip_stat_init(&stat);
    if (zip_source_stat(buffer_source, &stat) != 0 || zip_source_open(buffer_source) != 0) {
        throw std::runtime_error(zip_error_strerror(zip_source_error(buffer_source)));
    }
    auto close_guard = std::unique_ptr<zip_source_t, decltype(&zip_source_close)>(buffer_source, zip_source_close);
    Bytes result(static_cast<size_t>(stat.size));
    size_t offset = 0;
    while (offset < result.size()) {
        const auto got = zip_source_read(buffer_source, result.data() + offset, result.size() - offset);
        if (got <= 0) {
            throw std::runtime_error("Cannot read in-memory ZIP archive");
        }
        offset += static_cast<size_t>(got);
    }
    return result;
}
} // namespace splat_transform::io
