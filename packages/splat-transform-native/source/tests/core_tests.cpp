#include "gpu/backend.h"
#include "io/zip_archive.h"
#include <codec/codec.h>
#include <codec/quantization.h>
#include <spatial/clustering.h>
#include <splat/splat.h>
#include <utility/string.h>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numeric>

namespace {
using namespace splat_transform;

void lowercase_strings() {
    const std::u8string original = u8"场景/MODEL.LCC2";
    const auto expected = u8"场景/model.lcc2";
    auto mutable_name = original;
    auto movable_name = original;
    static_assert(std::same_as<decltype(utility::lower(mutable_name)), std::u8string&>);
    static_assert(std::same_as<decltype(utility::lower(original)), std::u8string>);
    static_assert(std::same_as<decltype(utility::lower(std::move(movable_name))), std::u8string>);
    if (&utility::lower(mutable_name) != &mutable_name || mutable_name != expected ||
        utility::lower(original) != expected || original != u8"场景/MODEL.LCC2" ||
        utility::lower(std::move(movable_name)) != expected) {
        throw std::runtime_error("Lowercase conversion changed its reference or UTF-8 semantics");
    }
}

template<typename Transform>
concept AcceptsQuantization = requires(
    const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& matrix,
    std::span<const splat::AttributeView> fields, Transform&& transform
) {
    { spatial::quantize_1d(matrix, std::forward<Transform>(transform)) } -> std::same_as<spatial::Quantization>;
    { spatial::quantize_1d(fields, std::forward<Transform>(transform)) } -> std::same_as<spatial::Quantization>;
};
static_assert(AcceptsQuantization<std::identity>);
static_assert(!AcceptsQuantization<int32_t>);
static_assert(!AcceptsQuantization<decltype([](const std::string&) { return 1.0; })>);
static_assert(!AcceptsQuantization<decltype([](double) {})>);
static_assert(!AcceptsQuantization<decltype([](double) { return std::string(); })>);

void device_registry() {
    gpu::detail::DeviceRegistry registry;
    static std::vector<std::pair<uint32_t, uint32_t>> calls;
    calls.clear();
    const auto first = [](uint32_t index) -> std::unique_ptr<gpu::detail::BackendDevice> {
        calls.emplace_back(1, index);
        return {};
    };
    const auto second = [](uint32_t index) -> std::unique_ptr<gpu::detail::BackendDevice> {
        calls.emplace_back(2, index);
        return {};
    };
    const auto rejects = [&](uint32_t index) {
        try {
            registry.create(index);
        } catch (const std::runtime_error&) {
            return;
        }
        throw std::runtime_error("Device registry accepted an unavailable global index");
    };
    if (!registry.devices().empty()) {
        throw std::runtime_error("Empty device registry reported devices");
    }
    rejects(0);
    // Separate backend batches may report the same hardware. Neither hardware
    // identifiers nor preexisting indices may merge entries or reset numbering.
    const gpu::DeviceInfo shared { .index = 99,
        .name = "shared adapter",
        .api = gpu::ApiType::Vulkan,
        .api_version = 4211045,
        .vendor_id = 4318,
        .device_id = 12036,
        .uuid = "shared-id" };
    registry.append({ shared, shared }, first);
    registry.append({}, second);
    registry.append({ shared, shared }, second);
    const auto devices = registry.devices();
    if (devices.size() != 4) {
        throw std::runtime_error("Device registry lost a backend entry");
    }
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto& device = devices[i];
        if (device.index != i || device.name != shared.name || device.api != shared.api ||
            device.api_version != shared.api_version || device.vendor_id != shared.vendor_id ||
            device.device_id != shared.device_id || device.uuid != shared.uuid) {
            throw std::runtime_error("Device registry changed metadata or failed to assign global indices");
        }
    }
    for (uint32_t index : { 2u, 1u, 3u, 0u }) {
        registry.create(index);
    }
    if (calls != std::vector<std::pair<uint32_t, uint32_t>> { { 2, 0 }, { 1, 1 }, { 2, 1 }, { 1, 0 } }) {
        throw std::runtime_error("Global device selection reached the wrong backend or local index");
    }

    // Backend enumeration failures must stay isolated so healthy backends still register.
    gpu::detail::DeviceRegistry resilient;
    const auto d3d12_enum = []() -> std::vector<gpu::DeviceInfo> {
        return { { .index = 5,
            .name = "d3d12 adapter",
            .api = gpu::ApiType::D3D12,
            .api_version = 0xc200,
            .vendor_id = 4318,
            .device_id = 12036,
            .uuid = "d3d12-luid" } };
    };
    const auto failing_vulkan = []() -> std::vector<gpu::DeviceInfo> {
        throw std::runtime_error("vulkan loader unavailable");
    };
    calls.clear();
    resilient.append_backend("D3D12", d3d12_enum, first);
    resilient.append_backend("Vulkan", failing_vulkan, second);
    const auto available = resilient.devices();
    if (available.size() != 1 || available[0].index != 0 || available[0].api != gpu::ApiType::D3D12) {
        throw std::runtime_error("Failed secondary backend blocked healthy backend enumeration");
    }
    auto [info, created] = resilient.create_with_info(0);
    (void)created;
    if (info.api != gpu::ApiType::D3D12 || info.name != "d3d12 adapter" ||
        calls != std::vector<std::pair<uint32_t, uint32_t>> { { 1, 0 } }) {
        throw std::runtime_error("Resilient registry dispatched to the wrong backend");
    }

    gpu::detail::DeviceRegistry all_failed;
    all_failed.append_backend("Vulkan", failing_vulkan, second);
    if (!all_failed.devices().empty()) {
        throw std::runtime_error("All-failed registry reported phantom devices");
    }
    bool reported_reason = false;
    try {
        all_failed.create(0);
    } catch (const std::runtime_error& error) {
        reported_reason = std::string_view(error.what()).find("vulkan loader unavailable") != std::string_view::npos;
    }
    if (!reported_reason) {
        throw std::runtime_error("All-failed registry lost per-backend failure diagnostics");
    }
}

void half_values() {
    for (uint32_t bits = 0; bits <= std::numeric_limits<uint16_t>::max(); ++bits) {
        const auto value = io::from_half(static_cast<uint16_t>(bits));
        const int32_t exponent = (bits >> 10) & 31;
        const auto fraction = bits & 1023;
        const bool negative = (bits & 0x8000) != 0;
        if (exponent == 31 && fraction) {
            if (!std::isnan(value) || std::signbit(value) != negative) {
                throw std::runtime_error("Half NaN sign or classification changed");
            }
            continue;
        }
        const float magnitude = exponent == 31  ? std::numeric_limits<float>::infinity()
                                : exponent == 0 ? std::ldexp(static_cast<float>(fraction), -24)
                                                : std::ldexp(static_cast<float>(1024 + fraction), exponent - 25);
        const float expected = std::copysign(magnitude, negative ? -1.0f : 1.0f);
        if (std::bit_cast<uint32_t>(value) != std::bit_cast<uint32_t>(expected)) {
            throw std::runtime_error("Half decode differs from its exact binary value");
        }
    }
}

void quantization() {
    Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> matrix(12, 3);
    for (Eigen::Index row = 0; row < matrix.rows(); ++row) {
        for (Eigen::Index column = 0; column < matrix.cols(); ++column) {
            matrix(row, column) = static_cast<float>((row * 5 + column) % 9) * 0.25f;
        }
    }
    const auto result = spatial::quantize_1d(matrix);
    for (Eigen::Index row = 0; row < matrix.rows(); ++row) {
        for (Eigen::Index column = 0; column < matrix.cols(); ++column) {
            size_t expected = 0;
            // Linear boundary traversal is independent of the binary-search implementation.
            for (; expected < 255; ++expected) {
                if (matrix(row, column) < std::midpoint(result.centroids[expected], result.centroids[expected + 1])) {
                    break;
                }
            }
            if (result.labels(row, column) != expected) {
                throw std::runtime_error("Quantization changed boundary ties or field order");
            }
        }
    }
    size_t calls = 0;
    auto transform = [offset = std::make_unique<double>(0.125), &calls](double value) {
        ++calls;
        return value * 2.5 - *offset;
    };
    static_assert(AcceptsQuantization<decltype(transform)&>);
    static_assert(AcceptsQuantization<decltype(transform)>);
    auto transformed = matrix;
    for (Eigen::Index i = 0; i < transformed.size(); ++i) {
        transformed.data()[i] = static_cast<float>(static_cast<double>(transformed.data()[i]) * 2.5 - 0.125);
    }
    const auto expected = spatial::quantize_1d(transformed);
    const auto actual = spatial::quantize_1d(matrix, transform);
    if (calls != static_cast<size_t>(matrix.size()) || actual.centroids != expected.centroids ||
        actual.labels != expected.labels) {
        throw std::runtime_error("Template quantization lost a captured or move-only transform");
    }
    splat::Splat data(static_cast<size_t>(matrix.rows()), 0);
    for (size_t i = 0; i < data.size(); ++i) {
        for (size_t c = 0; c < 3; ++c) {
            data.gaussians[i].scale[c] = matrix(i, c);
        }
    }
    const std::array fields { splat::AttributeView(data, splat::ScaleX), splat::AttributeView(data, splat::ScaleY),
        splat::AttributeView(data, splat::ScaleZ) };
    const auto attributes = spatial::quantize_1d(fields, std::move(transform));
    if (attributes.centroids != expected.centroids || attributes.labels != expected.labels) {
        throw std::runtime_error("Attribute and matrix quantization disagree");
    }
    const auto constant =
        spatial::quantize_1d(Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>::Constant(4, 2, 1));
    if (!constant.labels.isZero() || !std::ranges::all_of(constant.centroids, [](float value) { return value == 1; })) {
        throw std::runtime_error("Constant quantization changed its zero-bin convention");
    }
    if (spatial::quantize_1d(Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>(0, 3))
            .labels.size() != 0) {
        throw std::runtime_error("Empty quantization produced labels");
    }
    Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> shifted(512, 1);
    for (Eigen::Index row = 0; row < shifted.rows(); ++row) {
        shifted(row, 0) = 10000.0f + static_cast<float>(row % 65) * 0.001f;
    }
    const auto shifted_result = spatial::quantize_1d(shifted);
    for (Eigen::Index row = 0; row < shifted.rows(); ++row) {
        if (std::abs(shifted_result.centroids[shifted_result.labels(row, 0)] - shifted(row, 0)) > 0.002f) {
            throw std::runtime_error("Float quantization lost local differences at a large offset");
        }
    }
}
void codec_numeric() {
    for (float value : { -1000.0f, -1e-8f, 0.0f, 1e-8f, 1000.0f }) {
        const auto result = codec::signed_exp(codec::signed_log(value));
        if (std::abs(result - value) > std::abs(value) * 2e-6f) {
            throw std::runtime_error("Signed log/exp lost float precision");
        }
    }
    for (size_t count : { size_t { 0 }, size_t { 1 }, size_t { 17 }, size_t { 0x1000001 },
             static_cast<size_t>(std::numeric_limits<uint32_t>::max()) }) {
        const auto [width, height] = codec::texture_size(count);
        if (width % 4 || height % 4 || static_cast<uint64_t>(width) * height < count) {
            throw std::runtime_error("Texture dimensions do not cover the integer point count");
        }
    }
}
void image_codecs() {
    constexpr uint32_t WIDTH = 4, HEIGHT = 4;
    io::Bytes rgba(WIDTH * HEIGHT * 4);
    for (size_t i = 0; i < WIDTH * HEIGHT; ++i) {
        rgba[i * 4] = static_cast<std::byte>(i * 13);
        rgba[i * 4 + 1] = static_cast<std::byte>(255 - i * 11);
        rgba[i * 4 + 2] = static_cast<std::byte>((i % 4) * 63);
        rgba[i * 4 + 3] = static_cast<std::byte>(32 + i * 11);
    }
    const auto webp = codec::decode_webp(codec::encode_webp(rgba, WIDTH, HEIGHT));
    if (webp.width != WIDTH || webp.height != HEIGHT || webp.rgba != rgba) {
        throw std::runtime_error("Lossless WebP changed RGBA byte storage");
    }
    const auto avif = codec::decode_avif(codec::encode_avif(rgba, WIDTH, HEIGHT, 100));
    if (avif.width != WIDTH || avif.height != HEIGHT || avif.rgba.size() != rgba.size()) {
        throw std::runtime_error("AVIF changed RGBA byte storage dimensions");
    }
    for (size_t i = 0; i < rgba.size(); ++i) {
        const int32_t difference = std::abs(std::to_integer<int32_t>(avif.rgba[i]) - std::to_integer<int32_t>(rgba[i]));
        // Alpha is lossless; RGB passes through an integer YUV conversion.
        if (difference > (i % 4 == 3 ? 0 : 8)) {
            throw std::runtime_error("AVIF changed RGBA channel order or values");
        }
    }
}
} // namespace

int main() {
    try {
        using namespace splat_transform;
        const io::Bytes input { std::byte {}, std::byte { 1 }, std::byte { 2 }, std::byte { 255 }, std::byte {},
            std::byte { 3 }, std::byte { 17 }, std::byte { 42 } };
        if (codec::gunzip(codec::gzip(input)) != input ||
            codec::zstd_decompress(codec::zstd_compress(input)) != input) {
            throw std::runtime_error("Compression roundtrip failed");
        }
        io::Bytes large(9 * 1024 * 1024 + 117);
        uint32_t random = 12345;
        for (size_t i = 0; i < large.size(); ++i) {
            random = random * 1664525 + 1013904223;
            large[i] = i % 8 < 3 ? static_cast<std::byte>(random >> 24) : static_cast<std::byte>(i / 1024);
        }
        for (const bool gzip : { true, false }) {
            const auto encoded = gzip ? codec::gzip(large, 6) : codec::zstd_compress(large, 7);
            if ((gzip ? codec::gunzip(encoded) : codec::zstd_decompress(encoded)) != large) {
                throw std::runtime_error("Parallel compression corrupted block boundaries or checksums");
            }
        }
        const auto archive_bytes = io::zip({ { "a/data.bin", input } });
        if (io::ZipArchive(archive_bytes).read("a/data.bin") != input) {
            throw std::runtime_error("Archive roundtrip failed");
        }
        for (float value : { 0.0f, 1.0f, -1.0f, 0.5f, 65504.0f }) {
            if (io::from_half(io::to_half(value)) != value) {
                throw std::runtime_error("Half conversion failed");
            }
        }
        lowercase_strings();
        half_values();
        device_registry();
        quantization();
        codec_numeric();
        image_codecs();
        bool truncated = false;
        try {
            io::ByteReader reader(input);
            reader.take(9);
        } catch (const std::runtime_error&) {
            truncated = true;
        }
        if (!truncated) {
            throw std::runtime_error("Truncated input was accepted");
        }
        splat::Splat points(3, 0);
        points.gaussians[0].mean.x() = 2;
        points.gaussians[1].mean.x() = 0;
        points.gaussians[2].mean.x() = 1;
        if (splat::morton_order(points) != std::vector<uint32_t> { 1, 2, 0 }) {
            throw std::runtime_error("Morton order failed");
        }
        std::cout << "Core tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
