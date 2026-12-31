module;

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
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>
#else
#error "Unsupported platform"
#endif

export module splat_transform.io.core;

import std;
import splat_transform.third_party.eigen;
import splat_transform.third_party.json;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.splat;

namespace splat_transform::io {
inline constexpr size_t OS_IO_CHUNK_BYTES = 64 * 1024 * 1024;

#if defined(_WIN32)
static_assert(std::is_same_v<HANDLE, void*>);
#endif

template<typename T>
    requires std::is_trivially_copyable_v<T>
constexpr T from_bytes(std::array<std::byte, sizeof(T)> bytes, bool little_endian) noexcept {
    if constexpr (sizeof(T) == 1) {
        return std::bit_cast<T>(bytes);
    } else if constexpr (sizeof(T) == 2) {
        auto raw = std::bit_cast<uint16_t>(bytes);
        if (little_endian != (std::endian::native == std::endian::little)) {
            raw = std::byteswap(raw);
        }
        return std::bit_cast<T>(raw);
    } else if constexpr (sizeof(T) == 4) {
        auto raw = std::bit_cast<uint32_t>(bytes);
        if (little_endian != (std::endian::native == std::endian::little)) {
            raw = std::byteswap(raw);
        }
        return std::bit_cast<T>(raw);
    } else if constexpr (sizeof(T) == 8) {
        auto raw = std::bit_cast<uint64_t>(bytes);
        if (little_endian != (std::endian::native == std::endian::little)) {
            raw = std::byteswap(raw);
        }
        return std::bit_cast<T>(raw);
    } else {
        if (little_endian != (std::endian::native == std::endian::little)) {
            std::ranges::reverse(bytes);
        }
        return std::bit_cast<T>(bytes);
    }
}

template<typename T>
    requires std::is_trivially_copyable_v<T>
constexpr std::array<std::byte, sizeof(T)> to_bytes(T value, bool little_endian) noexcept {
    if constexpr (sizeof(T) == 1) {
        return std::bit_cast<std::array<std::byte, 1>>(value);
    } else if constexpr (sizeof(T) == 2) {
        auto raw = std::bit_cast<uint16_t>(value);
        if (little_endian != (std::endian::native == std::endian::little)) {
            raw = std::byteswap(raw);
        }
        return std::bit_cast<std::array<std::byte, 2>>(raw);
    } else if constexpr (sizeof(T) == 4) {
        auto raw = std::bit_cast<uint32_t>(value);
        if (little_endian != (std::endian::native == std::endian::little)) {
            raw = std::byteswap(raw);
        }
        return std::bit_cast<std::array<std::byte, 4>>(raw);
    } else if constexpr (sizeof(T) == 8) {
        auto raw = std::bit_cast<uint64_t>(value);
        if (little_endian != (std::endian::native == std::endian::little)) {
            raw = std::byteswap(raw);
        }
        return std::bit_cast<std::array<std::byte, 8>>(raw);
    } else {
        auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
        if (little_endian != (std::endian::native == std::endian::little)) {
            std::ranges::reverse(bytes);
        }
        return bytes;
    }
}

export using Bytes = std::vector<std::byte>;
export using Archive = ankerl::unordered_dense::map<std::string, Bytes>;
export using Json = nlohmann::ordered_json;

export inline Json bounds_json(const Eigen::AlignedBox3f& bounds) {
    return {
        { "min", { bounds.min().x(), bounds.min().y(), bounds.min().z() } },
        { "max", { bounds.max().x(), bounds.max().y(), bounds.max().z() } },
    };
}

export template<typename T>
    requires std::is_trivially_copyable_v<T>
T decode_scalar(const std::byte* source, bool little_endian = true) noexcept {
    std::array<std::byte, sizeof(T)> bytes;
    std::copy_n(source, sizeof(T), bytes.begin());
    return from_bytes<T>(bytes, little_endian);
}

export template<typename T>
    requires std::is_trivially_copyable_v<T>
void encode_scalar(std::byte* target, T value, bool little_endian = true) noexcept {
    const auto bytes = to_bytes(value, little_endian);
    std::copy_n(bytes.begin(), sizeof(T), target);
}

export class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> bytes) : bytes_(bytes) {}
    size_t remaining() const noexcept { return this->bytes_.size() - this->offset_; }
    std::span<const std::byte> take(size_t count) {
        if (count > this->remaining()) {
            throw std::runtime_error("Truncated input at byte " + std::to_string(this->offset_));
        }
        auto result = this->bytes_.subspan(this->offset_, count);
        this->offset_ += count;
        return result;
    }
    template<typename T>
        requires std::is_trivially_copyable_v<T>
    T read(bool little_endian = true) {
        return decode_scalar<T>(this->take(sizeof(T)).data(), little_endian);
    }
    template<typename T>
        requires std::is_trivially_copyable_v<T>
    T read_at(size_t offset, bool little_endian = true) const {
        if (offset > this->bytes_.size() || sizeof(T) > this->bytes_.size() - offset) {
            throw std::runtime_error("Invalid binary offset");
        }
        return decode_scalar<T>(this->bytes_.data() + offset, little_endian);
    }

private:
    std::span<const std::byte> bytes_;
    size_t offset_ = 0;
};

export template<typename T>
    requires std::is_trivially_copyable_v<T>
void append(Bytes& output, T value) {
    output.append_range(to_bytes(value, true));
}

export std::filesystem::path utf8_path(std::string_view path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

export std::string path_utf8(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return std::string(value.begin(), value.end());
}

export std::string filesystem_error_message(const std::filesystem::filesystem_error& error) {
    // Keep the operation and system diagnostic, then format each path ourselves.
    std::string message = error.std::system_error::what();
    for (const auto& path : { error.path1(), error.path2() }) {
        if (!path.empty()) {
            message += " [" + path.string() + ']';
        }
    }
    return message;
}

// Blocking positional file stream over native OS I/O
// (Win32 ReadFile/WriteFile and POSIX pread/pwrite).
export class FileStream {
public:
    enum class Access {
        Read,
        Write
    };

    FileStream(const std::filesystem::path& path, Access access) {
#if defined(_WIN32)
        HANDLE h = CreateFileW(
            path.c_str(), access == Access::Read ? GENERIC_READ : GENERIC_WRITE,
            access == Access::Read ? (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE) : FILE_SHARE_READ,
            nullptr, access == Access::Read ? OPEN_EXISTING : CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr
        );
        if (h == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            throw std::system_error(
                static_cast<int32_t>(error), std::system_category(),
                "Cannot open input/output file: " + path_utf8(path)
            );
        }
        if (access == Access::Read) {
            LARGE_INTEGER file_size {};
            if (!GetFileSizeEx(h, &file_size) || file_size.QuadPart < 0) {
                const auto error = GetLastError();
                CloseHandle(h);
                throw std::system_error(
                    static_cast<int32_t>(error), std::system_category(),
                    "Cannot query file size: " + path_utf8(path)
                );
            }
            this->length_ = static_cast<size_t>(file_size.QuadPart);
        }
        this->handle_ = h;
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        const int flags =
            access == Access::Read ? (O_RDONLY | O_CLOEXEC) : (O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC);
        int opened = -1;
        do {
            opened = ::open(path.c_str(), flags, 0666);
        } while (opened < 0 && errno == EINTR);
        if (opened < 0) {
            throw std::system_error(
                errno, std::generic_category(), "Cannot open input/output file: " + path_utf8(path)
            );
        }
        if (access == Access::Read) {
            struct stat st {};
            if (::fstat(opened, &st) != 0 || st.st_size < 0) {
                const int err = errno;
                ::close(opened);
                throw std::system_error(
                    err, std::generic_category(), "Cannot query file size: " + path_utf8(path)
                );
            }
            this->length_ = static_cast<size_t>(st.st_size);
        }
        this->fd_ = opened;
#else
#error "Unsupported platform"
#endif
    }

    ~FileStream() noexcept { this->close_quietly(); }

    FileStream(const FileStream&) = delete;
    FileStream& operator=(const FileStream&) = delete;

    FileStream(FileStream&& other) noexcept
#if defined(_WIN32)
        : handle_(std::exchange(other.handle_, nullptr)),
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        : fd_(std::exchange(other.fd_, -1)),
#else
#error "Unsupported platform"
#endif
          length_(std::exchange(other.length_, 0)),
          offset_(std::exchange(other.offset_, 0)) {
    }

    FileStream& operator=(FileStream&& other) noexcept {
        if (this != &other) {
            this->close_quietly();
#if defined(_WIN32)
            this->handle_ = std::exchange(other.handle_, nullptr);
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
            this->fd_ = std::exchange(other.fd_, -1);
#else
#error "Unsupported platform"
#endif
            this->length_ = std::exchange(other.length_, 0);
            this->offset_ = std::exchange(other.offset_, 0);
        }
        return *this;
    }

    size_t size() const noexcept { return this->length_; }

    size_t read(std::span<std::byte> target) {
        if (target.empty() || this->offset_ >= this->length_) {
            return 0;
        }
        target = target.first(std::min(target.size(), this->length_ - this->offset_));
        size_t count = 0;
#if defined(_WIN32)
        while (count < target.size()) {
            const DWORD want = static_cast<DWORD>(std::min(target.size() - count, OS_IO_CHUNK_BYTES));
            const uint64_t pos = static_cast<uint64_t>(this->offset_) + count;
            OVERLAPPED ov {};
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            DWORD got = 0;
            if (!ReadFile(this->handle_, target.data() + count, want, &got, &ov)) {
                const DWORD error = GetLastError();
                if (error == ERROR_HANDLE_EOF) {
                    count += got;
                    break;
                }
                throw std::system_error(static_cast<int32_t>(error), std::system_category(), "Cannot read input file");
            }
            count += got;
            if (got == 0) {
                break;
            }
        }
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        while (count < target.size()) {
            const size_t want = std::min(target.size() - count, OS_IO_CHUNK_BYTES);
            const off_t pos = static_cast<off_t>(this->offset_ + count);
            ssize_t got = -1;
            do {
                got = ::pread(this->fd_, target.data() + count, want, pos);
            } while (got < 0 && errno == EINTR);
            if (got < 0) {
                throw std::system_error(errno, std::generic_category(), "Cannot read input file");
            }
            if (got == 0) {
                break;
            }
            count += static_cast<size_t>(got);
        }
#else
#error "Unsupported platform"
#endif
        this->offset_ += count;
        return count;
    }

    void read_exact(size_t offset, std::span<std::byte> target) {
        if (offset > this->length_ || target.size() > this->length_ - offset) {
            throw std::runtime_error("Truncated input file");
        }
        this->seek(offset);
        size_t done = 0;
        while (done < target.size()) {
            const size_t got = this->read(target.subspan(done));
            if (got == 0) {
                throw std::runtime_error("Truncated input file");
            }
            done += got;
        }
    }

    void write(std::span<const std::byte> bytes) {
        if (bytes.empty()) {
            return;
        }
        size_t total = 0;
#if defined(_WIN32)
        while (total < bytes.size()) {
            const DWORD want = static_cast<DWORD>(std::min(bytes.size() - total, OS_IO_CHUNK_BYTES));
            const uint64_t pos = static_cast<uint64_t>(this->offset_) + total;
            OVERLAPPED ov {};
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFull);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            DWORD written = 0;
            if (!WriteFile(this->handle_, bytes.data() + total, want, &written, &ov)) {
                const DWORD error = GetLastError();
                throw std::system_error(
                    static_cast<int32_t>(error), std::system_category(), "Cannot write output file"
                );
            }
            if (written == 0) {
                throw std::runtime_error("Cannot write output file");
            }
            total += written;
        }
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        while (total < bytes.size()) {
            const size_t want = std::min(bytes.size() - total, OS_IO_CHUNK_BYTES);
            const off_t pos = static_cast<off_t>(this->offset_ + total);
            ssize_t written = -1;
            do {
                written = ::pwrite(this->fd_, bytes.data() + total, want, pos);
            } while (written < 0 && errno == EINTR);
            if (written < 0) {
                throw std::system_error(errno, std::generic_category(), "Cannot write output file");
            }
            if (written == 0) {
                throw std::runtime_error("Cannot write output file");
            }
            total += static_cast<size_t>(written);
        }
#else
#error "Unsupported platform"
#endif
        this->offset_ += bytes.size();
        this->length_ = std::max(this->length_, this->offset_);
    }

    void seek(size_t offset) noexcept { this->offset_ = offset; }

    void close() {
#if defined(_WIN32)
        if (this->handle_ != nullptr) {
            HANDLE h = this->handle_;
            this->handle_ = nullptr;
            if (!CloseHandle(h)) {
                const DWORD error = GetLastError();
                throw std::system_error(
                    static_cast<int32_t>(error), std::system_category(), "Cannot close input/output file"
                );
            }
        }
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        if (this->fd_ >= 0) {
            const int fd = this->fd_;
            this->fd_ = -1;
            if (::close(fd) != 0) {
                throw std::system_error(errno, std::generic_category(), "Cannot close input/output file");
            }
        }
#else
#error "Unsupported platform"
#endif
    }

private:
    void close_quietly() noexcept {
#if defined(_WIN32)
        if (this->handle_ != nullptr) {
            CloseHandle(this->handle_);
            this->handle_ = nullptr;
        }
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
        if (this->fd_ >= 0) {
            ::close(this->fd_);
            this->fd_ = -1;
        }
#else
#error "Unsupported platform"
#endif
    }

#if defined(_WIN32)
    void* handle_ = nullptr;
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
    int fd_ = -1;
#else
#error "Unsupported platform"
#endif
    size_t length_ = 0;
    size_t offset_ = 0;
};

export Bytes read_bytes(const std::filesystem::path& path) {
    FileStream stream(path, FileStream::Access::Read);
    Bytes bytes(stream.size());
    if (stream.read(bytes) != bytes.size()) {
        throw std::runtime_error("Cannot read complete input: " + path.string());
    }
    return bytes;
}

export void write_bytes(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    FileStream stream(path, FileStream::Access::Write);
    stream.write(bytes);
    stream.close();
}

export Json read_json(const std::filesystem::path& path) {
    const auto bytes = read_bytes(path);
    return Json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

export constexpr float from_half(uint16_t value) noexcept {
    const auto sign = static_cast<uint32_t>(value & 0x8000) << 16;
    int32_t exponent = (value >> 10) & 31;
    uint32_t fraction = value & 1023;
    uint32_t bits = 0;
    if (!exponent) {
        if (!fraction) {
            bits = sign;
        } else {
            const int32_t shift = 11 - std::bit_width(fraction);
            fraction <<= shift;
            exponent = -14 - shift;
            bits = sign | (static_cast<uint32_t>(exponent + 127) << 23) | ((fraction & 1023) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | (fraction ? 0x7fc00000 : 0x7f800000);
    } else {
        bits = sign | (static_cast<uint32_t>(exponent + 112) << 23) | (fraction << 13);
    }
    return std::bit_cast<float>(bits);
}

export constexpr uint16_t to_half(float value) noexcept {
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint32_t sign = (bits >> 16) & 0x8000;
    const int32_t exponent = static_cast<int32_t>((bits >> 23) & 255);
    const uint32_t fraction = bits & 0x7fffff;
    const int32_t shifted = exponent - 112;
    if (exponent == 255) {
        return static_cast<uint16_t>(sign | (fraction ? 0x7fff : 0x7c00));
    }
    if (shifted >= 31) {
        return static_cast<uint16_t>(sign | 0x7c00);
    }
    if (shifted <= 0) {
        return static_cast<uint16_t>(sign | (shifted < -10 ? 0 : ((fraction | 0x800000) >> (14 - shifted))));
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(shifted) << 10) | (fraction >> 13));
}

export using ShBits = std::array<int32_t, 4>;

export inline ShBits clamp_sh_bits(ShBits bits) {
    for (auto& bit_count : bits) {
        bit_count = std::clamp(bit_count, 1, 8);
    }
    return bits;
}

export struct FileOptions {
    static constexpr double default_color_error = 5.0;      // NOLINT(readability-identifier-naming)
    static constexpr ShBits default_sh_bits { 5, 4, 4, 4 }; // NOLINT(readability-identifier-naming)
    // Unsupported versions use the target format's default (SPZ 3, SOG 2).
    int32_t version = 0;
    int32_t compress_level = 6;
    size_t palette_size = 0;
    bool high_precision = false;
    bool enable_morton_sort = true;
    double color_error = default_color_error;
    ShBits sh_bits = default_sh_bits;
};

export inline uint32_t retained_sh_degree(
    uint32_t degree, uint32_t max_sh_degree, uint32_t format_maximum = splat::MAX_SH_DEGREE
) {
    if (degree > format_maximum) {
        throw std::runtime_error("Unsupported SH degree");
    }
    return std::min(degree, max_sh_degree);
}

export class IFile {
public:
    virtual ~IFile() = default;
    virtual std::string_view name() const noexcept = 0;
    // Highest SH degree representable by the configured format and version.
    virtual uint32_t max_sh_degree() const noexcept = 0;
    virtual splat::Splat read(
        const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE
    ) const = 0;
    // Empty indices on a non-empty splat denote identity order [0, splat.size()).
    virtual void write(const std::filesystem::path&, const splat::Splat&, std::span<const uint32_t>) const {
        throw std::runtime_error("Writing is unsupported for " + std::string(this->name()));
    }
    virtual uint64_t prepin_extra_bytes(size_t, uint32_t) const noexcept { return 64ULL << 20; }
    virtual bool requires_gpu() const noexcept { return false; }
    virtual bool preserve_bundle_order() const noexcept { return false; }
};

export enum class FileOperation {
    Read,
    Write,
};
} // namespace splat_transform::io
