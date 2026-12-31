module;

#include <zip.h>
#include <cstdio>

export module splat_transform.io.zip_archive;

import std;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.io.core;

namespace splat_transform::io {
std::atomic<uint64_t> zip_stage_counter { 0 };

struct ZipError {
    zip_error_t value {};
    ZipError() noexcept { zip_error_init(&this->value); }
    ~ZipError() noexcept { zip_error_fini(&this->value); }
    ZipError(const ZipError&) = delete;
    ZipError& operator=(const ZipError&) = delete;
};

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

export bool is_archive_metadata(std::string_view entry, std::string_view format) {
    const auto lower = utility::lower(entry);
    if (lower.starts_with("__macosx/") || lower.starts_with("__macosx\\") ||
        lower.contains("/__macosx/") || lower.contains("\\__macosx\\")) {
        return false;
    }
    const auto slash = lower.find_last_of("/\\");
    const auto filename = std::string_view(lower).substr(slash == std::string::npos ? 0 : slash + 1);
    if (format == ".sog") {
        return filename == "meta.json";
    }
    return !filename.starts_with("._") && filename.size() > format.size() && filename.ends_with(format);
}

// The input span remains alive for the duration of a buffer-backed archive reader.
export class ZipArchive {
public:
    class EntryStream {
    public:
        ~EntryStream() noexcept {
            if (this->file_) {
                zip_fclose(this->file_);
            }
        }
        EntryStream(EntryStream&& other) noexcept
            : file_(std::exchange(other.file_, nullptr)), name_(std::move(other.name_)),
              size_(std::exchange(other.size_, 0)) {}
        EntryStream& operator=(EntryStream&& other) noexcept {
            if (this != &other) {
                if (this->file_) {
                    zip_fclose(this->file_);
                }
                this->file_ = std::exchange(other.file_, nullptr);
                this->name_ = std::move(other.name_);
                this->size_ = std::exchange(other.size_, 0);
            }
            return *this;
        }
        EntryStream(const EntryStream&) = delete;
        EntryStream& operator=(const EntryStream&) = delete;

        size_t size() const noexcept { return this->size_; }

        void skip(size_t count) {
            if (count == 0) {
                return;
            }
            if (zip_file_is_seekable(this->file_) == 1 &&
                zip_fseek(this->file_, static_cast<zip_int64_t>(count), SEEK_CUR) == 0) {
                return;
            }
            Bytes discard(std::min<size_t>(count, 1024 * 1024));
            while (count > 0) {
                const size_t want = std::min(count, discard.size());
                this->read_exact(std::span(discard).first(want));
                count -= want;
            }
        }

        void read_exact(std::span<std::byte> target) {
            size_t done = 0;
            while (done < target.size()) {
                const auto got = zip_fread(this->file_, target.data() + done, target.size() - done);
                if (got <= 0) {
                    throw std::runtime_error("Truncated ZIP entry: " + this->name_);
                }
                done += static_cast<size_t>(got);
            }
        }

    private:
        friend class ZipArchive;
        EntryStream(zip_file_t* file, std::string name, size_t size) noexcept
            : file_(file), name_(std::move(name)), size_(size) {}
        zip_file_t* file_ = nullptr;
        std::string name_;
        size_t size_ = 0;
    };

    explicit ZipArchive(std::span<const std::byte> bytes) {
        ZipError error;
        this->archive_ = open_zip_source(
            zip_source_buffer_create(bytes.data(), bytes.size(), 0, &error.value), ZIP_RDONLY, error.value
        );
    }

    explicit ZipArchive(const std::filesystem::path& path) {
        ZipError error;
        this->archive_ = open_zip_source(create_file_zip_source(path, &error.value), ZIP_RDONLY, error.value);
    }

    ~ZipArchive() noexcept {
        if (this->archive_) {
            zip_discard(this->archive_);
        }
    }

    ZipArchive(ZipArchive&& other) noexcept : archive_(std::exchange(other.archive_, nullptr)) {}

    ZipArchive& operator=(ZipArchive&& other) noexcept {
        if (this != &other) {
            if (this->archive_) {
                zip_discard(this->archive_);
            }
            this->archive_ = std::exchange(other.archive_, nullptr);
        }
        return *this;
    }

    ZipArchive(const ZipArchive&) = delete;
    ZipArchive& operator=(const ZipArchive&) = delete;

    std::vector<std::string> entries() const {
        std::vector<std::string> result;
        const auto count = zip_get_num_entries(this->archive_, 0);
        if (count < 0) {
            throw std::runtime_error(zip_strerror(this->archive_));
        }
        for (zip_uint64_t i = 0; i < static_cast<uint64_t>(count); ++i) {
            const char* name = zip_get_name(this->archive_, i, 0);
            if (!name) {
                throw std::runtime_error(zip_strerror(this->archive_));
            }
            const std::string value(name);
            if (!value.empty() && value.back() != '/' && value.back() != '\\') {
                result.push_back(value);
            }
        }
        return result;
    }

    EntryStream open_entry(const std::string& name) const {
        zip_stat_t stat;
        if (zip_stat(this->archive_, name.c_str(), 0, &stat) != 0 ||
            stat.size > std::numeric_limits<size_t>::max()) {
            throw std::runtime_error("Cannot read ZIP entry: " + name);
        }
        std::string entry_name = name;
        auto* file = zip_fopen(this->archive_, entry_name.c_str(), 0);
        if (!file) {
            throw std::runtime_error(zip_strerror(this->archive_));
        }
        return EntryStream(file, std::move(entry_name), static_cast<size_t>(stat.size));
    }

    Bytes read(const std::string& name) const {
        auto entry = this->open_entry(name);
        Bytes output(entry.size());
        entry.read_exact(output);
        return output;
    }

    void extract_to(const std::string& name, const std::filesystem::path& destination) const {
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

private:
    zip_t* archive_ = nullptr;
};

// File-backed uncompressed (ZIP_CM_STORE) ZIP/ZIP64 writer powered by libzip.
// Entries are staged to ScratchStore temp files to keep RAM O(1) across writers,
// and committed atomically on finish() (or discarded without leaving partial output on error).
export class ZipStreamWriter {
public:
    explicit ZipStreamWriter(const std::filesystem::path& path) {
        ZipError error;
        this->archive_ = open_zip_source(
            create_file_zip_source(path, &error.value), ZIP_CREATE | ZIP_TRUNCATE, error.value
        );
    }

    ~ZipStreamWriter() noexcept {
        if (this->archive_) {
            zip_discard(this->archive_);
            this->archive_ = nullptr;
        }
        this->cleanup_staged();
    }

    ZipStreamWriter(ZipStreamWriter&& other) noexcept
        : archive_(std::exchange(other.archive_, nullptr)), stage_dir_(std::move(other.stage_dir_)),
          created_stage_dir_(std::exchange(other.created_stage_dir_, false)),
          staged_files_(std::exchange(other.staged_files_, {})),
          finished_(std::exchange(other.finished_, true)) {}

    ZipStreamWriter& operator=(ZipStreamWriter&& other) noexcept {
        if (this != &other) {
            if (this->archive_) {
                zip_discard(this->archive_);
            }
            this->cleanup_staged();
            this->archive_ = std::exchange(other.archive_, nullptr);
            this->stage_dir_ = std::move(other.stage_dir_);
            this->created_stage_dir_ = std::exchange(other.created_stage_dir_, false);
            this->staged_files_ = std::exchange(other.staged_files_, {});
            this->finished_ = std::exchange(other.finished_, true);
        }
        return *this;
    }

    ZipStreamWriter(const ZipStreamWriter&) = delete;
    ZipStreamWriter& operator=(const ZipStreamWriter&) = delete;

    void add_entry(std::string_view name, std::span<const std::byte> bytes) {
        if (this->finished_ || !this->archive_) {
            throw std::runtime_error("ZIP archive is already finalized");
        }
        if (this->stage_dir_.empty()) {
            const auto cache = storage::TieredCache::current();
            this->stage_dir_ = cache ? cache->scratch().directory() : std::filesystem::temp_directory_path();
            std::error_code ec;
            if (!std::filesystem::exists(this->stage_dir_, ec)) {
                std::filesystem::create_directories(this->stage_dir_);
                this->created_stage_dir_ = true;
            }
        }
        const auto staged_path =
            this->stage_dir_ /
            ("zip-stage-" + std::to_string(zip_stage_counter.fetch_add(1, std::memory_order_relaxed)) + ".bin");
        write_bytes(staged_path, bytes);
        this->staged_files_.push_back(staged_path);

        ZipError error;
        auto* entry_source = create_file_zip_source(staged_path, &error.value);
        if (!entry_source) {
            throw std::runtime_error(zip_error_strerror(&error.value));
        }
        add_stored_entry(this->archive_, name, entry_source);
    }

    void finish() {
        if (this->finished_) {
            return;
        }
        this->finished_ = true;
        auto* archive = std::exchange(this->archive_, nullptr);
        if (archive && zip_close(archive) != 0) {
            const std::string message = zip_strerror(archive);
            zip_discard(archive);
            this->cleanup_staged();
            throw std::runtime_error(message);
        }
        this->cleanup_staged();
    }

private:
    void cleanup_staged() noexcept {
        std::error_code ec;
        for (const auto& staged : this->staged_files_) {
            ec.clear();
            std::filesystem::remove(staged, ec);
        }
        this->staged_files_.clear();
        if (this->created_stage_dir_) {
            ec.clear();
            std::filesystem::remove(this->stage_dir_, ec);
            this->created_stage_dir_ = false;
        }
    }

    zip_t* archive_ = nullptr;
    std::filesystem::path stage_dir_;
    bool created_stage_dir_ = false;
    std::vector<std::filesystem::path> staged_files_;
    bool finished_ = false;
};

export Bytes zip(const Archive& files) {
    ZipError error;

    auto* buffer_source = zip_source_buffer_create(nullptr, 0, 0, &error.value);
    if (!buffer_source) {
        throw std::runtime_error(zip_error_strerror(&error.value));
    }
    auto source_guard = std::unique_ptr<zip_source_t, decltype(&zip_source_free)>(buffer_source, zip_source_free);

    zip_source_keep(buffer_source);
    auto* archive = open_zip_source(buffer_source, ZIP_CREATE | ZIP_TRUNCATE, error.value);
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
