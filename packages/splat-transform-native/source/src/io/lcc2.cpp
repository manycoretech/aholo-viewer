#include <io/lcc2.h>
#include <io/resource.h>
#include <storage/tiered_cache.h>
#include <utility/string.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <system_error>
#include <utility>
#include <vector>

namespace splat_transform::io {
namespace {
struct StagedTempFile {
    std::filesystem::path dir;
    std::filesystem::path path;
    bool created_dir = false;

    explicit StagedTempFile(std::string_view extension) {
        static std::atomic<uint64_t> counter { 0 };
        const auto cache = storage::TieredCache::current();
        this->dir = cache ? cache->scratch().directory() : std::filesystem::temp_directory_path();
        std::error_code ec;
        if (!std::filesystem::exists(this->dir, ec)) {
            std::filesystem::create_directories(this->dir);
            this->created_dir = true;
        }
        this->path = this->dir / ("lcc2-stage-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) +
                                  std::string(extension));
    }

    ~StagedTempFile() noexcept {
        std::error_code ec;
        if (!this->path.empty()) {
            std::filesystem::remove(this->path, ec);
        }
        if (this->created_dir) {
            ec.clear();
            std::filesystem::remove(this->dir, ec);
        }
    }

    StagedTempFile(const StagedTempFile&) = delete;
    StagedTempFile& operator=(const StagedTempFile&) = delete;
};
} // namespace

splat::Splat Lcc2File::read(const std::filesystem::path& path, uint32_t max_sh_degree) const {
    Resources resources(path, ".lcc2");
    const auto& meta = resources.meta;
    auto version = meta.value("version", "0.0.1");
    if (version != "0.0.1" && version != "0.0.2" && version != "0.0.3") {
        throw std::runtime_error("Unsupported LCC2 version");
    }
    const int32_t levels = meta.value("totalLevels", meta.value("lod_level", 0));
    if (levels < 1) {
        throw std::runtime_error("Invalid LCC2 level count");
    }
    auto extension = utility::lower(meta.value("splatType", ".sog"));
    if (!extension.starts_with('.')) {
        extension.insert(extension.begin(), '.');
    }
    if (extension == ".lcc" || extension == ".lcc2") {
        throw std::runtime_error("Nested LCC resources are unsupported");
    }
    const auto& root = meta.at("root");
    const auto& files = root.contains("splatFiles") ? root.at("splatFiles") : root.at("files");
    struct Selected {
        std::string name;
        std::string resolved;
        std::vector<Json> refs;
    };
    std::vector<Selected> selected;
    auto add = [&](const Json& ref) {
        auto name = files.at(ref.at("name").get<size_t>()).get<std::string>();
        if (!root.contains("splatFiles") && !utility::lower(std::as_const(name)).ends_with(extension)) {
            name += extension;
        }
        auto resolved = resources.resolve(name);
        auto found = std::find_if(selected.begin(), selected.end(), [&](const auto& value) {
            return value.resolved == resolved;
        });
        if (found == selected.end()) {
            selected.push_back({ std::move(name), std::move(resolved), { ref } });
        } else {
            found->refs.push_back(ref);
        }
    };
    const auto env = root.value("data", Json::object()).value("env", Json());
    const auto visit = [&](auto&& self, const Json& node, int32_t depth) -> void {
        const auto ref = node.value("data", Json::object()).value("3dgs", Json());
        if (depth == levels && ref.is_object() && (!env.is_object() || ref.at("name") != env.at("name"))) {
            add(ref);
        }
        if (depth < levels && node.contains("child")) {
            for (const auto& child : node.at("child")) {
                self(self, child, depth + 1);
            }
        }
    };
    visit(visit, root, 0);
    if (selected.empty()) {
        throw std::runtime_error("No LCC2 LOD0 resources");
    }
    if (env.is_object()) {
        add(env);
    }

    const auto format = create_file(extension);
    std::vector<splat::Splat> parts;
    parts.reserve(selected.size());

    for (const auto& [name, resolved, refs] : selected) {
        const bool is_local =
            !resources.is_archive() && !resolved.starts_with("http://") && !resolved.starts_with("https://");
        splat::Splat part = is_local
                                ? format->read(utf8_path(resolved), max_sh_degree)
                                : [&] {
                                      StagedTempFile staged(extension);
                                      resources.extract_to(name, staged.path);
                                      return format->read(staged.path, max_sh_degree);
                                  }();
        std::vector<std::pair<size_t, size_t>> ranges;
        ranges.reserve(refs.size());
        for (const auto& ref : refs) {
            const auto start = ref.value("start", static_cast<int64_t>(0));
            const auto count = ref.value("count", static_cast<int64_t>(part.size()) - start);
            if (start < 0 || count < 0 || static_cast<uint64_t>(start) + static_cast<uint64_t>(count) > part.size()) {
                throw std::runtime_error("Invalid LCC2 splat range");
            }
            ranges.emplace_back(static_cast<size_t>(start), static_cast<size_t>(start + count));
        }
        std::ranges::sort(ranges);
        std::vector<std::pair<size_t, size_t>> merged;
        for (auto [start, end] : ranges) {
            if (start >= end) {
                continue;
            }
            if (!merged.empty() && start <= merged.back().second) {
                merged.back().second = std::max(merged.back().second, end);
            } else {
                merged.emplace_back(start, end);
            }
        }
        if (merged.size() == 1 && merged[0].first == 0 && merged[0].second == part.size()) {
            parts.push_back(std::move(part));
        } else if (merged.empty()) {
            parts.emplace_back(0, part.sh_degree, part.table().cache());
        } else {
            if (part.size() > std::numeric_limits<uint32_t>::max()) {
                throw std::runtime_error("LCC2 part exceeds 32-bit index limit");
            }
            size_t total = 0;
            for (const auto& [start, end] : merged) {
                total += end - start;
            }
            std::vector<uint32_t> indices;
            indices.reserve(total);
            for (const auto& [start, end] : merged) {
                for (size_t i = start; i < end; ++i) {
                    indices.push_back(static_cast<uint32_t>(i));
                }
            }
            parts.push_back(std::move(part).select(indices));
        }
    }
    return splat::combine(std::move(parts));
}
} // namespace splat_transform::io
