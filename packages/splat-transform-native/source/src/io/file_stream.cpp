#include "file_stream.h"
#include <io/file.h>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>
#if defined(_WIN32)
#include <Windows.h>
static_assert(std::is_same_v<HANDLE, void*>);
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#error "Unsupported platform"
#endif

namespace splat_transform::io {
namespace {
constexpr size_t OS_IO_CHUNK_BYTES = 64 * 1024 * 1024;
} // namespace

FileStream::FileStream(const std::filesystem::path& path, Access access) {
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

FileStream::~FileStream() noexcept { this->close_quietly(); }

FileStream::FileStream(FileStream&& other) noexcept
#if defined(_WIN32)
    : handle_(std::exchange(other.handle_, nullptr)),
#elif defined(__linux__) || defined(__APPLE__) || defined(__unix__)
    : fd_(std::exchange(other.fd_, -1)),
#else
#error "Unsupported platform"
#endif
      length_(std::exchange(other.length_, 0)),
      offset_(std::exchange(other.offset_, 0)) {}

FileStream& FileStream::operator=(FileStream&& other) noexcept {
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

size_t FileStream::size() const noexcept { return this->length_; }

size_t FileStream::read(std::span<std::byte> target) {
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

void FileStream::read_exact(size_t offset, std::span<std::byte> target) {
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

void FileStream::write(std::span<const std::byte> bytes) {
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

void FileStream::seek(size_t offset) noexcept { this->offset_ = offset; }

void FileStream::close() {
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

void FileStream::close_quietly() noexcept {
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
} // namespace splat_transform::io
