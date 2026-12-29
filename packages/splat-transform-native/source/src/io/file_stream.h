#pragma once
#include <cstddef>
#include <filesystem>
#include <span>

namespace splat_transform::io {
// Blocking positional file stream over native OS I/O
// (Win32 ReadFile/WriteFile and POSIX pread/pwrite).
class FileStream {
public:
    enum class Access {
        Read,
        Write
    };
    FileStream(const std::filesystem::path& path, Access access);
    ~FileStream() noexcept;
    FileStream(const FileStream&) = delete;
    FileStream& operator=(const FileStream&) = delete;
    FileStream(FileStream&& other) noexcept;
    FileStream& operator=(FileStream&& other) noexcept;
    size_t size() const noexcept;
    size_t read(std::span<std::byte> target);
    void read_exact(size_t offset, std::span<std::byte> target);
    void write(std::span<const std::byte> bytes);
    void seek(size_t offset) noexcept;
    void close();

private:
    void close_quietly() noexcept;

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
} // namespace splat_transform::io
