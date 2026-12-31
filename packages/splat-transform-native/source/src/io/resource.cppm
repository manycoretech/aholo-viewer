module;

#include <curl/curl.h>

export module splat_transform.io.resource;

import std;
import splat_transform.third_party.json;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.io.core;
import splat_transform.io.zip_archive;

namespace splat_transform::io {
inline bool is_existing_regular_file(std::string_view candidate) {
    if (candidate.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(utf8_path(candidate), ec);
}

inline bool is_existing_directory(std::string_view candidate) {
    if (candidate.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(utf8_path(candidate), ec);
}

inline bool has_existing_ca_dir_list(std::string_view raw) {
    if (raw.empty()) {
        return false;
    }
    if (is_existing_directory(raw)) {
        return true;
    }
    size_t start = 0;
    while (start < raw.size()) {
        size_t search_from = start;
#if defined(_WIN32)
        if (start + 2 < raw.size() &&
            ((raw[start] >= 'A' && raw[start] <= 'Z') || (raw[start] >= 'a' && raw[start] <= 'z')) &&
            raw[start + 1] == ':' && (raw[start + 2] == '/' || raw[start + 2] == '\\')) {
            search_from = start + 2;
        }
#endif
        const size_t colon = raw.find(':', search_from);
        const std::string_view segment =
            colon == std::string_view::npos ? raw.substr(start) : raw.substr(start, colon - start);
        if (!segment.empty() && is_existing_directory(segment)) {
            return true;
        }
        if (colon == std::string_view::npos) {
            break;
        }
        start = colon + 1;
    }
    return false;
}

export struct LinuxCaConfig {
    std::string ca_info;
    std::string ca_path;
};

export inline constexpr std::array<std::string_view, 7> DEFAULT_LINUX_CA_FILES {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/ca-bundle.pem",
    "/etc/pki/tls/cacert.pem",
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    "/etc/ssl/cert.pem",
    "/etc/ssl/certs/ca-bundle.crt",
};

export inline constexpr std::array<std::string_view, 3> DEFAULT_LINUX_CA_DIRS {
    "/etc/ssl/certs",
    "/etc/pki/tls/certs",
    "/system/etc/security/cacerts",
};

export template<typename EnvLookup>
    requires std::convertible_to<std::invoke_result_t<EnvLookup&, const char*>, const char*>
inline LinuxCaConfig probe_linux_ca_config(
    EnvLookup&& get_env,
    std::span<const std::string_view> file_candidates = DEFAULT_LINUX_CA_FILES,
    std::span<const std::string_view> dir_candidates = DEFAULT_LINUX_CA_DIRS
) {
    LinuxCaConfig config;
    for (const char* env_name : std::array<const char*, 2> { "CURL_CA_BUNDLE", "SSL_CERT_FILE" }) {
        if (const char* raw = get_env(env_name); raw != nullptr && raw[0] != '\0') {
            const std::string_view candidate(raw);
            if (is_existing_regular_file(candidate)) {
                config.ca_info.assign(candidate);
                break;
            }
        }
    }
    if (config.ca_info.empty()) {
        for (const std::string_view candidate : file_candidates) {
            if (is_existing_regular_file(candidate)) {
                config.ca_info.assign(candidate);
                break;
            }
        }
    }
    if (const char* raw = get_env("SSL_CERT_DIR"); raw != nullptr && raw[0] != '\0') {
        const std::string_view candidate(raw);
        if (has_existing_ca_dir_list(candidate)) {
            config.ca_path.assign(candidate);
        }
    }
    if (config.ca_path.empty()) {
        for (const std::string_view candidate : dir_candidates) {
            if (is_existing_directory(candidate)) {
                config.ca_path.assign(candidate);
                break;
            }
        }
    }
    return config;
}

export inline LinuxCaConfig probe_linux_ca_config() {
    return probe_linux_ca_config([](const char* name) noexcept -> const char* {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
        return std::getenv(name);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    });
}

void http_get(const std::string& url, std::move_only_function<void(std::span<const std::byte>)> on_chunk) {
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
        std::move_only_function<void(std::span<const std::byte>)>& write;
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

// Resource paths are relative to metadata, including within ZIP archives.
export class Resources {
public:
    using EntryStream = ZipArchive::EntryStream;

    Resources(const std::filesystem::path& path, std::string_view format) {
        std::array<std::byte, 4> signature {};
        size_t read_count = 0;
        {
            FileStream stream(path, FileStream::Access::Read);
            read_count = stream.read(signature);
            stream.close();
        }
        if (read_count >= 4 && signature[0] == std::byte { 'P' } && signature[1] == std::byte { 'K' }) {
            this->archive_.emplace(path);
            this->meta = this->index_archive(format);
        } else {
            this->directory_ = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
            this->meta = read_json(path);
        }
    }

    ~Resources() = default;
    Resources(Resources&&) = default;
    Resources& operator=(Resources&&) = default;
    Resources(const Resources&) = delete;
    Resources& operator=(const Resources&) = delete;

    bool is_archive() const noexcept { return this->archive_.has_value(); }

    std::optional<std::string> try_resolve(std::string_view name) const {
        if (name.starts_with("https://") || name.starts_with("http://")) {
            return std::string(name);
        }
        std::string normalized(name);
        std::ranges::replace(normalized, '\\', '/');
        const auto relative = utf8_path(normalized).lexically_normal();
        const auto path = this->directory_ / relative;
        const auto by_filename = this->directory_ / relative.filename();
        if (this->archive_) {
            for (const auto& candidate : { path, relative, by_filename }) {
                const auto entry =
                    this->entries_.find(utility::lower(candidate.lexically_normal().generic_u8string()));
                if (entry != this->entries_.end()) {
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
            for (const auto& search_dir : { path.parent_path(), this->directory_ }) {
                if (!search_dir.empty() && std::filesystem::is_directory(search_dir)) {
                    for (const auto& entry : std::filesystem::directory_iterator(search_dir)) {
                        if (entry.is_regular_file() &&
                            utility::lower(entry.path().filename().u8string()) == folded_name) {
                            return path_utf8(entry.path());
                        }
                    }
                }
            }
        }
        return std::nullopt;
    }

    std::string resolve(const std::string& name) const {
        if (auto resolved = this->try_resolve(name)) {
            return std::move(*resolved);
        }
        std::string normalized = name;
        std::ranges::replace(normalized, '\\', '/');
        const auto relative = utf8_path(normalized).lexically_normal();
        throw std::runtime_error("Missing resource: " + relative.string());
    }

    Bytes read(const std::string& name) const {
        const auto path = this->resolve(name);
        if (path.starts_with("https://") || path.starts_with("http://")) {
            Bytes result;
            http_get(path, [&](std::span<const std::byte> chunk) { result.append_range(chunk); });
            return result;
        }
        if (this->archive_) {
            return this->archive_->read(path);
        }
        return read_bytes(utf8_path(path));
    }

    EntryStream open_archive_entry(const std::string& name) const {
        if (!this->archive_) {
            throw std::runtime_error("Resource source is not a ZIP archive");
        }
        return this->archive_->open_entry(this->resolve(name));
    }

    void extract_to(const std::string& name, const std::filesystem::path& destination) const {
        const auto path = this->resolve(name);
        if (path.starts_with("https://") || path.starts_with("http://")) {
            FileStream output(destination, FileStream::Access::Write);
            http_get(path, [&](std::span<const std::byte> chunk) { output.write(chunk); });
            output.close();
            return;
        }
        if (this->archive_) {
            this->archive_->extract_to(path, destination);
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

    Json meta; // NOLINT(readability-identifier-naming)

private:
    Json index_archive(std::string_view format) {
        std::vector<std::string> candidates;
        for (auto& name : this->archive_->entries()) {
            std::string normalized = name;
            std::ranges::replace(normalized, '\\', '/');
            const auto entry = utf8_path(normalized).lexically_normal();
            if (is_archive_metadata(name, format)) {
                this->directory_ = entry.parent_path();
                candidates.push_back(name);
            }
            this->entries_.try_emplace(utility::lower(entry.generic_u8string()), std::move(name));
        }
        if (candidates.size() != 1) {
            throw std::runtime_error("Archive must contain exactly one " + std::string(format) + " metadata file");
        }
        const auto metadata = this->archive_->read(candidates[0]);
        return Json::parse(std::string_view(reinterpret_cast<const char*>(metadata.data()), metadata.size()));
    }

    std::filesystem::path directory_;
    std::optional<ZipArchive> archive_;
    ankerl::unordered_dense::map<std::u8string, std::string> entries_;
};
} // namespace splat_transform::io
