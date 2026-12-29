#include "stream_reader.h"
#include "zip_archive.h"
#include <io/esz.h>
#include <io/ksplat.h>
#include <io/lcc.h>
#include <io/lcc2.h>
#include <io/ply.h>
#include <io/sog.h>
#include <io/splat.h>
#include <io/spz.h>
#include <utility/logger.h>
#include <utility/string.h>
#include <storage/tiered_cache.h>
#include <cstdint>
#include <limits>

namespace splat_transform::io {
namespace {
struct Format {
    std::string_view extension;
    bool writable;
    std::unique_ptr<IFile> (*create)(const FileOptions&);
};
template<typename T>
std::unique_ptr<IFile> make_file(const FileOptions&) { return std::make_unique<T>(); }
const std::array FORMATS {
    Format { ".ply", true, make_file<PlyFile> },
    Format {
        ".spz",
        true,
        [](const FileOptions& options) -> std::unique_ptr<IFile> {
            return std::make_unique<SpzFile>(options.version, options.compress_level, options.sh_bits, true);
        },
    },
    Format {
        ".uspz",
        true,
        [](const FileOptions& options) -> std::unique_ptr<IFile> {
            return std::make_unique<SpzFile>(3, 6, options.sh_bits, false);
        },
    },
    Format { ".splat", true, make_file<SplatFile> },
    Format {
        ".sog",
        true,
        [](const FileOptions& options) -> std::unique_ptr<IFile> {
            return std::make_unique<SogFile>(options.version, options.palette_size, options.color_error);
        },
    },
    Format { ".json", false, make_file<SogFile> },
    Format {
        ".esz",
        true,
        [](const FileOptions& options) -> std::unique_ptr<IFile> {
            return std::make_unique<EszFile>(options.high_precision, options.sh_bits);
        },
    },
    Format { ".ksplat", false, make_file<KsplatFile> },
    Format { ".lcc", false, make_file<LccFile> },
    Format { ".lcc2", false, make_file<Lcc2File> },
};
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
} // namespace

void IFile::write(const std::filesystem::path&, const splat::Splat&, std::span<const uint32_t>) const {
    throw std::runtime_error("Writing is unsupported for " + std::string(this->name()));
}
std::unique_ptr<IFile> create_file(std::string_view extension, const FileOptions& options, FileOperation operation) {
    const auto normalized = utility::lower(std::string(extension));
    const auto found = std::ranges::find(FORMATS, normalized, &Format::extension);
    if (found == FORMATS.end() || (operation == FileOperation::Write && !found->writable)) {
        throw std::runtime_error(
            std::string("Unsupported ") + (operation == FileOperation::Read ? "input" : "output") +
            " format: " + normalized
        );
    }
    return found->create(options);
}
splat::Splat read_splat(const std::filesystem::path& path, uint32_t max_sh_degree) {
    auto extension = utility::lower(path.extension().string());
    if (extension == ".zip") {
        extension = archive_format(ZipArchive(path).entries());
    }
    auto result = create_file(extension)->read(path, max_sh_degree);
    result.block_offsets = { 0 };
    result.block_counts = { result.size() };
    return result;
}
void write_splat(const std::filesystem::path& path, const splat::Splat& splat, const FileOptions& options) {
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
    bool is_identity = true;
    for (size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] != i) {
            is_identity = false;
            break;
        }
    }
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
