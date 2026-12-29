#pragma once
#include <io/file.h>

namespace splat_transform::io {
class LccFile final : public IFile {
public:
    std::string_view name() const noexcept override { return "LCC"; }
    uint32_t max_sh_degree() const noexcept override { return 3; }
    splat::Splat read(const std::filesystem::path& path, uint32_t max_sh_degree = splat::MAX_SH_DEGREE) const override;
};
} // namespace splat_transform::io
