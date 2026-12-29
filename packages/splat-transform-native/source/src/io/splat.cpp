#include <io/splat.h>
#include "file_stream.h"
#include "stream_reader.h"
#include <codec/quantization.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace splat_transform::io {
namespace {
splat::Splat read_splat_stream(StreamReader& input) {
    splat::Splat result(input.remaining() / 32, 0);
    const size_t page_bytes = splat_chunk_bytes(splat::ColBase, 0);
    decode_records(
        input, result.size(), 32,
        [&](std::span<const std::byte> bytes, size_t first, size_t count) {
            ByteReader reader(bytes);
            const size_t end = first + count;
            for (size_t row = first; row < end;) {
                const size_t page = row >> splat::Splat::PAGE_SHIFT;
                const size_t local_begin = row & splat::Splat::PAGE_MASK;
                const size_t rows_in_page = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                const bool full_page = local_begin == 0 && rows_in_page == result.page_row_count(page);
                auto chunk = result.pin_write_chunk(page, splat::ColBase, full_page, storage::PinHint::Streaming);
                auto xs = chunk.x(), ys = chunk.y(), zs = chunk.z(), alphas = chunk.alpha();
                auto sxs = chunk.scale_x(), sys = chunk.scale_y(), szs = chunk.scale_z();
                auto qxs = chunk.quat_x(), qys = chunk.quat_y(), qzs = chunk.quat_z(), qws = chunk.quat_w();
                auto rs = chunk.red(), gs = chunk.green(), bs = chunk.blue();
                for (size_t k = 0; k < rows_in_page; ++k) {
                    const size_t l = local_begin + k;
                    xs[l] = reader.read<float>();
                    ys[l] = reader.read<float>();
                    zs[l] = reader.read<float>();
                    sxs[l] = reader.read<float>();
                    sys[l] = reader.read<float>();
                    szs[l] = reader.read<float>();
                    rs[l] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                    gs[l] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                    bs[l] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                    alphas[l] = static_cast<float>(reader.read<uint8_t>() / 255.0f);
                    const float qw = (static_cast<int32_t>(reader.read<uint8_t>()) - 128) / 128.0f;
                    const float qx = (static_cast<int32_t>(reader.read<uint8_t>()) - 128) / 128.0f;
                    const float qy = (static_cast<int32_t>(reader.read<uint8_t>()) - 128) / 128.0f;
                    const float qz = (static_cast<int32_t>(reader.read<uint8_t>()) - 128) / 128.0f;
                    Eigen::Quaternionf q(qw, qx, qy, qz);
                    q.normalize();
                    qxs[l] = q.x();
                    qys[l] = q.y();
                    qzs[l] = q.z();
                    qws[l] = q.w();
                }
                row += rows_in_page;
            }
        },
        page_bytes
    );
    return result;
}

void encode_splat_row(const splat::SplatChunkReadView& chunk, size_t local, std::byte* dst) noexcept {
    encode_scalar(dst + 0, chunk.x()[local]);
    encode_scalar(dst + 4, chunk.y()[local]);
    encode_scalar(dst + 8, chunk.z()[local]);
    encode_scalar(dst + 12, chunk.scale_x()[local]);
    encode_scalar(dst + 16, chunk.scale_y()[local]);
    encode_scalar(dst + 20, chunk.scale_z()[local]);
    const std::array<float, 4> rgba { chunk.red()[local], chunk.green()[local], chunk.blue()[local],
        chunk.alpha()[local] };
    for (size_t c = 0; c < 4; ++c) {
        dst[24 + c] = codec::quantize_byte(rgba[c] * 255);
    }
    const float qw = chunk.quat_w()[local];
    const float sign = qw < 0 ? -1.0f : 1.0f;
    const std::array<float, 4> wxyz { qw, chunk.quat_x()[local], chunk.quat_y()[local], chunk.quat_z()[local] };
    for (size_t c = 0; c < 4; ++c) {
        dst[28 + c] = codec::quantize_byte(sign * wxyz[c] * 128 + 128);
    }
}
} // namespace
splat::Splat SplatFile::read(const std::filesystem::path& path, uint32_t) const {
    StreamReader reader(path);
    return read_splat_stream(reader);
}
void SplatFile::write(
    const std::filesystem::path& path, const splat::Splat& data, std::span<const uint32_t> indices
) const {
    const RowOrder order(data, indices);
    const auto pinned_chunks =
        order.empty() ? std::vector<splat::SplatChunkReadView> {} : prepin_if_l1(data, splat::ColBase);
    const size_t batch_rows = std::min(order.size(), splat::Splat::PAGE_ROWS);
    Bytes buffer(batch_rows * 32);
    FileStream stream(path, FileStream::Access::Write);
    for (size_t first = 0; first < order.size(); first += splat::Splat::PAGE_ROWS) {
        const size_t count = std::min(splat::Splat::PAGE_ROWS, order.size() - first);
        for_each_indexed_range(
            data, pinned_chunks, order, first, count, splat::ColBase, true,
            [&](size_t out_row, const splat::SplatChunkReadView& chunk, size_t local) {
                encode_splat_row(chunk, local, buffer.data() + (out_row - first) * 32);
            }
        );
        stream.write(std::span(buffer).first(count * 32));
    }
    stream.close();
}
} // namespace splat_transform::io
