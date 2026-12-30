#include "data_support.h"
#include <algorithm>
#include <array>

namespace splat_transform::pipeline {
Eigen::Vector3f read_vector3(const io::Json& value) {
    std::array<float, 3> coordinates;
    if (value.is_object()) {
        coordinates = { value.at("x").get<float>(), value.at("y").get<float>(), value.at("z").get<float>() };
    } else {
        value.get_to(coordinates);
    }
    return Eigen::Map<const Eigen::Vector3f>(coordinates.data());
}
ComputeBackend parse_backend_value(const io::Json& value, std::string_view prefix) {
    if (value.is_string()) {
        const auto& name = value.get_ref<const std::string&>();
        if (name == "cpu") {
            return ComputeBackend::Cpu;
        }
        if (name == "gpu") {
            return ComputeBackend::Gpu;
        }
    }
    throw std::runtime_error(std::string(prefix) + " backend must be cpu or gpu");
}
ComputeBackend parse_compute_backend(
    const io::Json& config, ComputeBackend default_backend, std::string_view prefix
) {
    if (!config.contains("backend")) {
        return default_backend;
    }
    return parse_backend_value(config.at("backend"), prefix);
}
void single_block(splat::Splat& data) {
    data.block_offsets = { 0 };
    data.block_counts = { data.size() };
    data.compute_bounding_box();
}
void copy_partition_range(
    const splat::Splat& src, size_t src_offset, splat::Splat& dst, size_t dst_offset, size_t count, uint32_t mask
) {
    if (!count) {
        return;
    }
    const size_t src_sh = src.sh_count();
    const size_t dst_sh = dst.sh_count();
    if (mask == splat::ColSH && (src_sh == 0 || dst_sh == 0)) {
        return;
    }
    const size_t copy_sh = std::min(src_sh, dst_sh);
    size_t copied = 0;
    while (copied < count) {
        const size_t s_row = src_offset + copied;
        const size_t d_row = dst_offset + copied;
        const size_t s_page = s_row >> splat::Splat::PAGE_SHIFT;
        const size_t s_off = s_row & splat::Splat::PAGE_MASK;
        const size_t d_page = d_row >> splat::Splat::PAGE_SHIFT;
        const size_t d_off = d_row & splat::Splat::PAGE_MASK;
        const size_t step = std::min({ count - copied, splat::Splat::PAGE_ROWS - s_off, splat::Splat::PAGE_ROWS - d_off });
        const bool overwrite_all = (d_off == 0 && step == dst.page_row_count(d_page));
        auto s_view = src.pin_read_chunk(s_page, mask, storage::PinHint::Streaming);
        auto d_view = dst.pin_write_chunk(d_page, mask, overwrite_all, storage::PinHint::Streaming);
        if (mask == splat::ColHot) {
            std::copy_n(s_view.x().data() + s_off, step, d_view.x().data() + d_off);
            std::copy_n(s_view.y().data() + s_off, step, d_view.y().data() + d_off);
            std::copy_n(s_view.z().data() + s_off, step, d_view.z().data() + d_off);
            std::copy_n(s_view.alpha().data() + s_off, step, d_view.alpha().data() + d_off);
        } else if (mask == splat::ColShape) {
            std::copy_n(s_view.scale_x().data() + s_off, step, d_view.scale_x().data() + d_off);
            std::copy_n(s_view.scale_y().data() + s_off, step, d_view.scale_y().data() + d_off);
            std::copy_n(s_view.scale_z().data() + s_off, step, d_view.scale_z().data() + d_off);
            std::copy_n(s_view.quat_x().data() + s_off, step, d_view.quat_x().data() + d_off);
            std::copy_n(s_view.quat_y().data() + s_off, step, d_view.quat_y().data() + d_off);
            std::copy_n(s_view.quat_z().data() + s_off, step, d_view.quat_z().data() + d_off);
            std::copy_n(s_view.quat_w().data() + s_off, step, d_view.quat_w().data() + d_off);
        } else if (mask == splat::ColColor) {
            std::copy_n(s_view.red().data() + s_off, step, d_view.red().data() + d_off);
            std::copy_n(s_view.green().data() + s_off, step, d_view.green().data() + d_off);
            std::copy_n(s_view.blue().data() + s_off, step, d_view.blue().data() + d_off);
        } else if (mask == splat::ColSH) {
            if (src_sh == dst_sh) {
                std::copy_n(
                    s_view.sh_rest().data() + s_off * src_sh, step * src_sh, d_view.sh_rest().data() + d_off * dst_sh
                );
            } else {
                for (size_t i = 0; i < step; ++i) {
                    auto dst_row_span = d_view.sh_row(d_off + i);
                    std::copy_n(s_view.sh_row(s_off + i).data(), copy_sh, dst_row_span.data());
                    std::fill(dst_row_span.begin() + copy_sh, dst_row_span.end(), 0.0f);
                }
            }
        }
        copied += step;
    }
}
} // namespace splat_transform::pipeline
