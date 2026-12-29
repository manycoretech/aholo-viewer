#pragma once
#include <io/file.h>
#include <cstdint>

namespace splat_transform::io {
class EszFile final : public IFile {
public:
    explicit EszFile(bool high_precision = false, ShBits sh_bits = FileOptions::default_sh_bits)
        : high_precision_(high_precision), sh_bits_(clamp_sh_bits(sh_bits)) {}
    std::string_view name() const noexcept override { return "ESZ"; }
    uint32_t max_sh_degree() const noexcept override { return 3; }
    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override;
    void write(
        const std::filesystem::path& path, const splat::Splat& splat, std::span<const uint32_t> indices
    ) const override;
    uint64_t prepin_extra_bytes(size_t row_count, uint32_t sh_degree) const noexcept override;

private:
    bool high_precision_;
    ShBits sh_bits_;
};
} // namespace splat_transform::io
