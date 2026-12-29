#pragma once
#include <array>
#include <concepts>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace splat_transform::io {
struct LinuxCaConfig {
    std::string ca_info;
    std::string ca_path;
};

inline constexpr std::array<std::string_view, 7> default_linux_ca_files {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/ca-bundle.pem",
    "/etc/pki/tls/cacert.pem",
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    "/etc/ssl/cert.pem",
    "/etc/ssl/certs/ca-bundle.crt",
};

inline constexpr std::array<std::string_view, 3> default_linux_ca_dirs {
    "/etc/ssl/certs",
    "/etc/pki/tls/certs",
    "/system/etc/security/cacerts",
};

namespace detail {
inline std::filesystem::path to_probe_path(std::string_view raw) {
    return std::filesystem::path(std::u8string(raw.begin(), raw.end()));
}

inline bool is_existing_regular_file(std::string_view candidate) {
    if (candidate.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(to_probe_path(candidate), ec);
}

inline bool is_existing_directory(std::string_view candidate) {
    if (candidate.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(to_probe_path(candidate), ec);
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
        if (
            start + 2 < raw.size() &&
            ((raw[start] >= 'A' && raw[start] <= 'Z') || (raw[start] >= 'a' && raw[start] <= 'z')) &&
            raw[start + 1] == ':' && (raw[start + 2] == '/' || raw[start + 2] == '\\')
        ) {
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
} // namespace detail

template<typename EnvLookup>
    requires std::convertible_to<std::invoke_result_t<EnvLookup&, const char*>, const char*>
inline LinuxCaConfig probe_linux_ca_config(
    EnvLookup&& get_env,
    std::span<const std::string_view> file_candidates = default_linux_ca_files,
    std::span<const std::string_view> dir_candidates = default_linux_ca_dirs
) {
    LinuxCaConfig config;
    for (const char* env_name : std::array<const char*, 2> { "CURL_CA_BUNDLE", "SSL_CERT_FILE" }) {
        if (const char* raw = get_env(env_name); raw != nullptr && raw[0] != '\0') {
            const std::string_view candidate(raw);
            if (detail::is_existing_regular_file(candidate)) {
                config.ca_info.assign(candidate);
                break;
            }
        }
    }
    if (config.ca_info.empty()) {
        for (const std::string_view candidate : file_candidates) {
            if (detail::is_existing_regular_file(candidate)) {
                config.ca_info.assign(candidate);
                break;
            }
        }
    }
    if (const char* raw = get_env("SSL_CERT_DIR"); raw != nullptr && raw[0] != '\0') {
        const std::string_view candidate(raw);
        if (detail::has_existing_ca_dir_list(candidate)) {
            config.ca_path.assign(candidate);
        }
    }
    if (config.ca_path.empty()) {
        for (const std::string_view candidate : dir_candidates) {
            if (detail::is_existing_directory(candidate)) {
                config.ca_path.assign(candidate);
                break;
            }
        }
    }
    return config;
}

inline LinuxCaConfig probe_linux_ca_config() {
    return probe_linux_ca_config([](const char* name) noexcept -> const char* { return std::getenv(name); });
}
} // namespace splat_transform::io
