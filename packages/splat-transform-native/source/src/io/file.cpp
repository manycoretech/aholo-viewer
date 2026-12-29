#include <io/file.h>
#include "file_stream.h"
#include <algorithm>
#include <cstdint>
#include <memory>

namespace splat_transform::io {
std::filesystem::path utf8_path(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}
std::string path_utf8(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return std::string(value.begin(), value.end());
}
std::string filesystem_error_message(const std::filesystem::filesystem_error& error) {
    // Keep the operation and system diagnostic, then format each path ourselves.
    std::string message = error.std::system_error::what();
    for (const auto& path : { error.path1(), error.path2() }) {
        if (!path.empty()) {
            message += " [" + path.string() + ']';
        }
    }
    return message;
}
Bytes read_bytes(const std::filesystem::path& path) {
    FileStream stream(path, FileStream::Access::Read);
    Bytes bytes(stream.size());
    if (stream.read(bytes) != bytes.size()) {
        throw std::runtime_error("Cannot read complete input: " + path.string());
    }
    return bytes;
}
void write_bytes(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    FileStream stream(path, FileStream::Access::Write);
    stream.write(bytes);
    stream.close();
}
float from_half(uint16_t value) {
    const auto sign = static_cast<uint32_t>(value & 0x8000) << 16;
    int32_t exponent = (value >> 10) & 31;
    uint32_t fraction = value & 1023;
    uint32_t bits;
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
uint16_t to_half(float value) {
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
} // namespace splat_transform::io
