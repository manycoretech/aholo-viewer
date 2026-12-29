#pragma once

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#elif defined(__linux__)
#include <charconv>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#endif

namespace splat_transform::utility::platform_limits {

#if defined(_WIN32)

template<typename T>
inline bool query_current_job_object_info(JOBOBJECTINFOCLASS info_class, T& out) noexcept {
    BOOL in_job = FALSE;
    if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) || !in_job) {
        return false;
    }
    DWORD returned_len = 0;
    return QueryInformationJobObject(
               nullptr, info_class, &out, static_cast<DWORD>(sizeof(T)), &returned_len
           ) != 0;
}

#elif defined(__linux__)

struct CgroupPaths {
    std::string v2_rel;
    std::string v1_rel;
    bool has_v2 = false;
    bool has_v1 = false;
};

inline CgroupPaths parse_proc_self_cgroup(std::string_view v1_controller) {
    CgroupPaths result;
    std::ifstream cgroup_file("/proc/self/cgroup");
    std::string line;
    while (std::getline(cgroup_file, line)) {
        const size_t first_colon = line.find(':');
        if (first_colon == std::string::npos) {
            continue;
        }
        const size_t second_colon = line.find(':', first_colon + 1);
        if (second_colon == std::string::npos) {
            continue;
        }
        const std::string_view controllers(line.data() + first_colon + 1, second_colon - first_colon - 1);
        const std::string path = line.substr(second_colon + 1);
        if (controllers.empty()) {
            result.v2_rel = path;
            result.has_v2 = true;
            continue;
        }
        size_t pos = 0;
        while (pos <= controllers.size()) {
            const size_t comma = controllers.find(',', pos);
            const std::string_view item =
                comma == std::string_view::npos ? controllers.substr(pos) : controllers.substr(pos, comma - pos);
            if (item == v1_controller) {
                result.v1_rel = path;
                result.has_v1 = true;
                break;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    }
    return result;
}

inline std::filesystem::path join_cgroup_subpath(const std::filesystem::path& root, std::string_view rel_path) {
    while (!rel_path.empty() && rel_path.front() == '/') {
        rel_path.remove_prefix(1);
    }
    while (!rel_path.empty() && (rel_path.back() == '\r' || rel_path.back() == '\n')) {
        rel_path.remove_suffix(1);
    }
    if (rel_path.empty()) {
        return root;
    }
    return root / std::filesystem::path(rel_path);
}

template<std::integral T>
inline bool parse_integer_token(std::string_view token, T& out) noexcept {
    if (token.empty()) {
        return false;
    }
    T value {};
    const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), value);
    if (ec != std::errc {} || ptr != token.data() + token.size()) {
        return false;
    }
    out = value;
    return true;
}

template<std::integral T>
inline bool read_first_integer_file(const std::filesystem::path& path, T& out) {
    std::ifstream file(path);
    if (!file) {
        return false;
    }
    std::string token;
    if (!(file >> token)) {
        return false;
    }
    return parse_integer_token(token, out);
}

template<std::invocable<const std::filesystem::path&> Fn>
inline void walk_cgroup_hierarchy(
    const std::filesystem::path& root,
    std::string_view rel_path,
    Fn&& visitor
) {
    std::filesystem::path dir = join_cgroup_subpath(root, rel_path);
    while (true) {
        visitor(dir);
        if (dir == root || !dir.has_parent_path() || dir.parent_path() == dir) {
            break;
        }
        dir = dir.parent_path();
    }
}

#endif

} // namespace splat_transform::utility::platform_limits
