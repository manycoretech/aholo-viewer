#include "zip_archive.h"
#include <utility/string.h>
#include <zip.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>

namespace splat_transform::io {
bool is_archive_metadata(const std::string& entry, std::string_view format) {
    const auto slash = entry.rfind('/');
    const auto filename = utility::lower(entry.substr(slash == std::string::npos ? 0 : slash + 1));
    if (format == ".sog") {
        return filename == "meta.json";
    }
    return !filename.starts_with("._") && filename.size() > format.size() && filename.ends_with(format);
}

struct ZipArchive::Impl {
    std::unique_ptr<zip_t, decltype(&zip_discard)> archive { nullptr, zip_discard };
};

ZipArchive::ZipArchive(std::span<const std::byte> bytes) : impl_(std::make_unique<Impl>()) {
    zip_error_t error;
    zip_error_init(&error);
    auto guard = std::unique_ptr<zip_error_t, decltype(&zip_error_fini)>(&error, zip_error_fini);
    auto* source = zip_source_buffer_create(bytes.data(), bytes.size(), 0, &error);
    if (!source) {
        throw std::runtime_error(zip_error_strerror(&error));
    }
    auto* archive = zip_open_from_source(source, ZIP_RDONLY, &error);
    if (!archive) {
        zip_source_free(source);
        throw std::runtime_error(zip_error_strerror(&error));
    }
    this->impl_->archive.reset(archive);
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
        if (!value.empty() && value.back() != '/') {
            result.push_back(value);
        }
    }
    return result;
}

Bytes ZipArchive::read(const std::string& name) const {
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
    Bytes output(static_cast<size_t>(stat.size));
    size_t offset = 0;
    while (offset < output.size()) {
        const auto count = zip_fread(file.get(), output.data() + offset, output.size() - offset);
        if (count <= 0) {
            throw std::runtime_error("Truncated ZIP entry: " + name);
        }
        offset += static_cast<size_t>(count);
    }
    return output;
}
} // namespace splat_transform::io
