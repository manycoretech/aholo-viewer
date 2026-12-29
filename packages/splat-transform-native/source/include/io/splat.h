#pragma once
#include <io/file.h>
#include <cstdint>

namespace splat_transform::io {
class SplatFile final : public IFile {
public:
    std::string_view name() const noexcept override { return "SPLAT"; }
    uint32_t max_sh_degree() const noexcept override { return 0; }
    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override;
    void write(
        const std::filesystem::path& path, const splat::Splat& splat, std::span<const uint32_t> indices
    ) const override;
};
} // namespace splat_transform::io
