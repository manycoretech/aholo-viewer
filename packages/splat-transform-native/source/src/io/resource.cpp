#include <io/resource.h>
#include "ca_probe.h"
#include "file_stream.h"
#include "zip_archive.h"
#include <utility/string.h>
#include <ankerl/unordered_dense.h>
#include <curl/curl.h>
#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <exception>
#include <utility>

namespace splat_transform::io {
namespace {
template<std::invocable<std::span<const std::byte>> WriteCallback>
void http_get(const std::string& url, WriteCallback&& on_chunk) {
    static const int32_t initialized = [] {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
            throw std::runtime_error("Cannot initialize HTTP client");
        }
        return 0;
    }();
    static_cast<void>(initialized);
    auto handle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>(curl_easy_init(), curl_easy_cleanup);
    if (!handle) {
        throw std::bad_alloc();
    }
    struct CallbackState {
        WriteCallback& write;
        std::exception_ptr error;
    } state { on_chunk, nullptr };
    curl_easy_setopt(handle.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(handle.get(), CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(handle.get(), CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#if defined(__linux__)
    static const LinuxCaConfig ca_config = probe_linux_ca_config();
    curl_easy_setopt(handle.get(), CURLOPT_CAINFO, ca_config.ca_info.empty() ? nullptr : ca_config.ca_info.c_str());
    curl_easy_setopt(handle.get(), CURLOPT_CAPATH, ca_config.ca_path.empty() ? nullptr : ca_config.ca_path.c_str());
#endif
    curl_easy_setopt(handle.get(), CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(
        handle.get(), CURLOPT_WRITEFUNCTION,
        +[](char* data, size_t size, size_t count, void* user) -> size_t {
            auto& callback = *static_cast<CallbackState*>(user);
            const size_t total = size * count;
            try {
                callback.write(std::as_bytes(std::span(data, total)));
                return total;
            } catch (...) {
                callback.error = std::current_exception();
                return 0;
            }
        }
    );
    const auto status = curl_easy_perform(handle.get());
    if (state.error) {
        std::rethrow_exception(state.error);
    }
    if (status != CURLE_OK) {
        throw std::runtime_error(curl_easy_strerror(status));
    }
}
} // namespace

struct Resources::EntryStream::Impl {
    ZipArchive::EntryStream entry;
};

Resources::EntryStream::EntryStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Resources::EntryStream::~EntryStream() = default;
Resources::EntryStream::EntryStream(EntryStream&&) noexcept = default;
Resources::EntryStream& Resources::EntryStream::operator=(EntryStream&&) noexcept = default;
size_t Resources::EntryStream::size() const noexcept { return this->impl_->entry.size(); }
void Resources::EntryStream::skip(size_t count) { this->impl_->entry.skip(count); }
void Resources::EntryStream::read_exact(std::span<std::byte> target) { this->impl_->entry.read_exact(target); }

struct Resources::Impl {
    std::filesystem::path directory;
    std::unique_ptr<ZipArchive> archive;
    ankerl::unordered_dense::map<std::u8string, std::string> entries;

    Json index_archive(const std::string& format) {
        std::vector<std::string> candidates;
        for (auto& name : this->archive->entries()) {
            std::string normalized = name;
            std::ranges::replace(normalized, '\\', '/');
            const auto entry = utf8_path(normalized).lexically_normal();
            if (is_archive_metadata(name, format)) {
                this->directory = entry.parent_path();
                candidates.push_back(name);
            }
            this->entries.try_emplace(utility::lower(entry.generic_u8string()), std::move(name));
        }
        if (candidates.size() != 1) {
            throw std::runtime_error("Archive must contain exactly one " + format + " metadata file");
        }
        const auto metadata = this->archive->read(candidates[0]);
        return Json::parse(std::string_view(reinterpret_cast<const char*>(metadata.data()), metadata.size()));
    }
};
Resources::Resources(const std::filesystem::path& path, const std::string& format) : impl_(std::make_unique<Impl>()) {
    std::array<std::byte, 4> signature {};
    size_t read_count = 0;
    {
        FileStream stream(path, FileStream::Access::Read);
        read_count = stream.read(signature);
        stream.close();
    }
    if (read_count >= 4 && signature[0] == std::byte { 'P' } && signature[1] == std::byte { 'K' }) {
        this->impl_->archive = std::make_unique<ZipArchive>(path);
        this->meta = this->impl_->index_archive(format);
    } else {
        const auto bytes = read_bytes(path);
        this->impl_->directory = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
        this->meta = Json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    }
}
Resources::~Resources() = default;
bool Resources::is_archive() const noexcept { return static_cast<bool>(this->impl_->archive); }
std::string Resources::resolve(const std::string& name) const {
    if (name.starts_with("https://") || name.starts_with("http://")) {
        return name;
    }
    std::string normalized = name;
    std::ranges::replace(normalized, '\\', '/');
    const auto relative = utf8_path(normalized).lexically_normal();
    const auto path = this->impl_->directory / relative;
    const auto by_filename = this->impl_->directory / relative.filename();
    if (this->impl_->archive) {
        for (const auto& candidate : { path, relative, by_filename }) {
            const auto entry =
                this->impl_->entries.find(utility::lower(candidate.lexically_normal().generic_u8string()));
            if (entry != this->impl_->entries.end()) {
                return entry->second;
            }
        }
    } else {
        for (const auto& candidate : { path, by_filename }) {
            if (std::filesystem::is_regular_file(candidate)) {
                return path_utf8(candidate);
            }
        }
        const auto folded_name = utility::lower(relative.filename().u8string());
        for (const auto& search_dir : { path.parent_path(), this->impl_->directory }) {
            if (!search_dir.empty() && std::filesystem::is_directory(search_dir)) {
                for (const auto& entry : std::filesystem::directory_iterator(search_dir)) {
                    if (entry.is_regular_file() && utility::lower(entry.path().filename().u8string()) == folded_name) {
                        return path_utf8(entry.path());
                    }
                }
            }
        }
    }
    throw std::runtime_error("Missing resource: " + relative.string());
}
Bytes Resources::read(const std::string& name) const {
    const auto path = this->resolve(name);
    if (path.starts_with("https://") || path.starts_with("http://")) {
        Bytes result;
        http_get(path, [&](std::span<const std::byte> chunk) {
            result.insert(result.end(), chunk.begin(), chunk.end());
        });
        return result;
    }
    if (this->impl_->archive) {
        return this->impl_->archive->read(path);
    }
    return read_bytes(utf8_path(path));
}
Resources::EntryStream Resources::open_archive_entry(const std::string& name) const {
    if (!this->impl_->archive) {
        throw std::runtime_error("Resource source is not a ZIP archive");
    }
    const auto path = this->resolve(name);
    return EntryStream(std::make_unique<EntryStream::Impl>(EntryStream::Impl { this->impl_->archive->open_entry(path) }));
}
void Resources::extract_to(const std::string& name, const std::filesystem::path& destination) const {
    const auto path = this->resolve(name);
    if (path.starts_with("https://") || path.starts_with("http://")) {
        FileStream output(destination, FileStream::Access::Write);
        http_get(path, [&](std::span<const std::byte> chunk) { output.write(chunk); });
        output.close();
        return;
    }
    if (this->impl_->archive) {
        this->impl_->archive->extract_to(path, destination);
        return;
    }
    FileStream input(utf8_path(path), FileStream::Access::Read);
    FileStream output(destination, FileStream::Access::Write);
    Bytes chunk(std::min<size_t>(input.size(), 1024 * 1024));
    while (size_t n = input.read(chunk)) {
        output.write(std::span(chunk).first(n));
    }
    output.close();
}
} // namespace splat_transform::io
