export module splat_transform.io.format;

import std;
import splat_transform.utility.core;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io.core;
import splat_transform.io.zip_archive;
import splat_transform.io.stream_reader;
import splat_transform.io.resource;
import splat_transform.io.ply;
import splat_transform.io.spz;
import splat_transform.io.splat;
import splat_transform.io.ksplat;
import splat_transform.io.lcc;
import splat_transform.io.sog;
import splat_transform.io.esz;

namespace splat_transform::io {
std::atomic<uint64_t> lcc2_stage_counter { 0 };

struct StagedTempFile {
    std::filesystem::path dir;
    std::filesystem::path path;
    bool created_dir = false;

    explicit StagedTempFile(std::string_view extension) {
        const auto cache = storage::TieredCache::current();
        this->dir = cache ? cache->scratch().directory() : std::filesystem::temp_directory_path();
        std::error_code ec;
        if (!std::filesystem::exists(this->dir, ec)) {
            std::filesystem::create_directories(this->dir);
            this->created_dir = true;
        }
        this->path = this->dir /
                     ("lcc2-stage-" + std::to_string(lcc2_stage_counter.fetch_add(1, std::memory_order_relaxed)) +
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

struct Format {
    std::string_view extension;
    bool writable;
    std::unique_ptr<IFile> (*create)(const FileOptions&);
};

template<typename T>
std::unique_ptr<IFile> make_file(const FileOptions&) {
    return std::make_unique<T>();
}

std::unique_ptr<IFile> make_spz_file(const FileOptions& options) {
    return std::make_unique<SpzFile>(options.version, options.compress_level, options.sh_bits, true);
}

std::unique_ptr<IFile> make_uspz_file(const FileOptions& options) {
    return std::make_unique<SpzFile>(3, 6, options.sh_bits, false);
}

std::unique_ptr<IFile> make_sog_file(const FileOptions& options) {
    return std::make_unique<SogFile>(options.version, options.palette_size, options.color_error);
}

std::unique_ptr<IFile> make_esz_file(const FileOptions& options) {
    return std::make_unique<EszFile>(options.high_precision, options.sh_bits);
}

inline constexpr std::array LEAF_FORMATS {
    Format { ".ply", true, make_file<PlyFile> },
    Format { ".spz", true, make_spz_file },
    Format { ".uspz", true, make_uspz_file },
    Format { ".splat", true, make_file<SplatFile> },
    Format { ".sog", true, make_sog_file },
    Format { ".json", false, make_file<SogFile> },
    Format { ".esz", true, make_esz_file },
    Format { ".ksplat", false, make_file<KsplatFile> },
};

std::unique_ptr<IFile> create_leaf_file(
    std::string_view extension, const FileOptions& options = {}, FileOperation operation = FileOperation::Read
) {
    const auto normalized = utility::lower(extension);
    const auto found = std::ranges::find(LEAF_FORMATS, normalized, &Format::extension);
    if (found == LEAF_FORMATS.end() || (operation == FileOperation::Write && !found->writable)) {
        throw std::runtime_error(
            std::string("Unsupported ") + (operation == FileOperation::Read ? "input" : "output") +
            " format: " + normalized
        );
    }
    return found->create(options);
}

export class Lcc2File final : public IFile {
public:
    std::string_view name() const noexcept override { return "LCC2"; }
    uint32_t max_sh_degree() const noexcept override { return 4; }

    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override {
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
            auto found = std::ranges::find(selected, resolved, &Selected::resolved);
            if (found == selected.end()) {
                selected.push_back({ std::move(name), std::move(resolved), { ref } });
            } else {
                found->refs.push_back(ref);
            }
        };
        const auto env = root.value("data", Json::object()).value("env", Json());
        const auto visit = [&](this auto&& self, const Json& node, int32_t depth) -> void {
            const auto ref = node.value("data", Json::object()).value("3dgs", Json());
            if (depth == levels && ref.is_object() && (!env.is_object() || ref.at("name") != env.at("name"))) {
                add(ref);
            }
            if (depth < levels && node.contains("child")) {
                for (const auto& child : node.at("child")) {
                    self(child, depth + 1);
                }
            }
        };
        visit(root, 0);
        if (selected.empty()) {
            throw std::runtime_error("No LCC2 LOD0 resources");
        }
        if (env.is_object()) {
            add(env);
        }

        const auto format = create_leaf_file(extension);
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
                if (start < 0 || count < 0 ||
                    static_cast<uint64_t>(start) + static_cast<uint64_t>(count) > part.size()) {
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
                    indices.append_range(std::views::iota(static_cast<uint32_t>(start), static_cast<uint32_t>(end)));
                }
                parts.push_back(std::move(part).select(indices));
            }
        }
        return splat::combine(std::move(parts));
    }
};

constexpr auto make_all_formats() {
    std::array<Format, LEAF_FORMATS.size() + 2> all {};
    std::ranges::copy(LEAF_FORMATS, all.begin());
    all[LEAF_FORMATS.size()] = Format { ".lcc", false, make_file<LccFile> };
    all[LEAF_FORMATS.size() + 1] = Format { ".lcc2", false, make_file<Lcc2File> };
    return all;
}

inline constexpr auto FORMATS = make_all_formats();

std::string archive_format(const std::vector<std::string>& entries) {
    // Highest-priority metadata wins, independently of ZIP entry order.
    for (const std::string_view format : { ".lcc2", ".lcc", ".sog" }) {
        for (const auto& entry : entries) {
            if (is_archive_metadata(entry, format)) {
                return std::string(format);
            }
        }
    }
    throw std::runtime_error("Unsupported ZIP splat format");
}

export std::unique_ptr<IFile> create_file(
    std::string_view extension, const FileOptions& options = {}, FileOperation operation = FileOperation::Read
) {
    const auto normalized = utility::lower(extension);
    const auto found = std::ranges::find(FORMATS, normalized, &Format::extension);
    if (found == FORMATS.end() || (operation == FileOperation::Write && !found->writable)) {
        throw std::runtime_error(
            std::string("Unsupported ") + (operation == FileOperation::Read ? "input" : "output") +
            " format: " + normalized
        );
    }
    return found->create(options);
}

export splat::Splat read_splat(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) {
    auto extension = utility::lower(path.extension().string());
    if (extension == ".zip") {
        extension = archive_format(ZipArchive(path).entries());
    }
    auto result = create_file(extension)->read(path, max_sh_degree);
    result.block_offsets = { 0 };
    result.block_counts = { result.size() };
    return result;
}

export void write_splat(const std::filesystem::path& path, const splat::Splat& splat, const FileOptions& options = {}) {
    if (splat.size() > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("Splat count exceeds 32-bit index limit");
    }
    auto format = create_file(path.extension().string(), options, FileOperation::Write);
    const auto maximum = format->max_sh_degree();
    if (maximum < splat.sh_degree) {
        utility::logger().warn(
            path.string(), " supports up to SH", maximum, ". Writing SH", maximum, " from SH", splat.sh_degree, " input."
        );
    }
    if (!options.enable_morton_sort || splat.empty()) {
        format->write(path, splat, {});
        return;
    }
    storage::ScopedReservation index_reservation;
    auto cache = splat.table().cache() ? splat.table().cache() : storage::TieredCache::current();
    if (cache) {
        index_reservation = cache->budget().reserve_compute(static_cast<uint64_t>(splat.size()) * sizeof(uint32_t));
    }
    std::vector<uint32_t> indices = splat::morton_order(splat);
    const bool is_identity = std::ranges::equal(
        indices, std::views::iota(uint32_t { 0 }, static_cast<uint32_t>(indices.size()))
    );
    if (is_identity) {
        std::vector<uint32_t>().swap(indices);
        index_reservation.release();
        format->write(path, splat, {});
        return;
    }
    // Pre-permute out-of-core clouds partition-by-partition so multi-pass writers
    // scan sequentially without random L2 cold-SH page thrashing. Skip when all
    // pages can be atomically claimed and pre-pinned in L1 RAM (avoiding an extra
    // full Splat copy and L2 spill), and skip SOG because its SH clustering reads
    // sequentially via FeatureView and depends on input row ordering.
    if (format->name() == "SOG") {
        format->write(path, splat, indices);
        return;
    }
    const uint32_t degree = std::min(splat.sh_degree, maximum);
    const uint32_t pin_mask = splat::ColBase | (degree > 0 ? splat::ColSH : 0);
    const uint64_t extra = format->prepin_extra_bytes(indices.size(), degree);
    storage::ScopedPrepinClaim claim =
        cache ? cache->try_claim_prepin(splat_pin_bytes(splat, pin_mask), extra) : storage::ScopedPrepinClaim {};
    if (!cache || claim) {
        ScopedPrepinHandoff handoff(splat, pin_mask, std::move(claim));
        format->write(path, splat, indices);
        return;
    }
    splat::Splat source = splat;
    if (maximum < source.sh_degree) {
        source.limit_sh_degree(maximum);
    }
    splat::Splat ordered = std::move(source).select(indices);
    std::vector<uint32_t>().swap(indices);
    index_reservation.release();
    format->write(path, ordered, {});
}
} // namespace splat_transform::io
