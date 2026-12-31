module;

#include <avif/avif_cxx.h>
#include <webp/decode.h>
#include <webp/encode.h>

export module splat_transform.codec.image;

import std;
import splat_transform.utility.core;
import splat_transform.codec.quantization;

namespace splat_transform::codec {
export inline constexpr uint32_t MAX_WEBP_DIMENSION = 16383u;

export struct Image {
    Bytes rgba;
    uint32_t width = 0;
    uint32_t height = 0;
};

export Bytes encode_webp(
    std::span<const std::byte> rgba, uint32_t width, uint32_t height, bool lossless = true, float quality = 70
) {
    if (rgba.size() != static_cast<size_t>(width) * height * 4 || !width || !height ||
        width > MAX_WEBP_DIMENSION || height > MAX_WEBP_DIMENSION) {
        throw std::runtime_error("Invalid WebP image dimensions");
    }
    WebPConfig config;
    WebPPicture picture;
    if (!WebPConfigPreset(&config, WEBP_PRESET_DEFAULT, quality) || !WebPPictureInit(&picture)) {
        throw std::runtime_error("Cannot initialize WebP encoder");
    }
    auto picture_guard = std::unique_ptr<WebPPicture, decltype(&WebPPictureFree)>(&picture, WebPPictureFree);
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    auto writer_guard =
        std::unique_ptr<WebPMemoryWriter, decltype(&WebPMemoryWriterClear)>(&writer, WebPMemoryWriterClear);
    config.lossless = lossless;
    config.exact = 1;
    picture.use_argb = lossless;
    picture.width = static_cast<int32_t>(width);
    picture.height = static_cast<int32_t>(height);
    picture.writer = WebPMemoryWrite;
    picture.custom_ptr = &writer;
    if (!WebPPictureImportRGBA(
            &picture, reinterpret_cast<const uint8_t*>(rgba.data()), static_cast<int32_t>(4 * width)
        ) ||
        !WebPEncode(&config, &picture)) {
        throw std::runtime_error("WebP encode failed");
    }
    return Bytes(std::from_range, std::as_bytes(std::span(writer.mem, writer.size)));
}

export Image decode_webp(std::span<const std::byte> bytes) {
    int32_t width = 0, height = 0;
    const auto* src = reinterpret_cast<const uint8_t*>(bytes.data());
    if (!WebPGetInfo(src, bytes.size(), &width, &height) || width <= 0 || height <= 0 ||
        static_cast<uint32_t>(width) > MAX_WEBP_DIMENSION || static_cast<uint32_t>(height) > MAX_WEBP_DIMENSION) {
        throw std::runtime_error("WebP decode failed");
    }
    const size_t stride = static_cast<size_t>(width) * 4;
    const size_t total_bytes = stride * static_cast<size_t>(height);
    Image output { Bytes(total_bytes), static_cast<uint32_t>(width), static_cast<uint32_t>(height) };
    if (!WebPDecodeRGBAInto(
            src, bytes.size(), reinterpret_cast<uint8_t*>(output.rgba.data()), total_bytes, static_cast<int32_t>(stride)
        )) {
        throw std::runtime_error("WebP decode failed");
    }
    return output;
}

export Bytes encode_avif(std::span<const std::byte> rgba, uint32_t width, uint32_t height, int32_t quality) {
    if (rgba.size() != static_cast<size_t>(width) * height * 4 || !width || !height) {
        throw std::runtime_error("Invalid AVIF image dimensions");
    }
    avif::ImagePtr image(avifImageCreate(width, height, 8, AVIF_PIXEL_FORMAT_YUV444));
    avif::EncoderPtr encoder(avifEncoderCreate());
    if (!image || !encoder) {
        throw std::bad_alloc();
    }
    avifRGBImage rgb {};
    avifRGBImageSetDefaults(&rgb, image.get());
    rgb.pixels = reinterpret_cast<uint8_t*>(const_cast<std::byte*>(rgba.data()));
    rgb.rowBytes = width * 4;
    if (avifImageRGBToYUV(image.get(), &rgb) != AVIF_RESULT_OK) {
        throw std::runtime_error("AVIF RGB conversion failed");
    }
    encoder->quality = quality;
    encoder->qualityAlpha = AVIF_QUALITY_LOSSLESS;
    encoder->maxThreads = 1;
    avifRWData output = AVIF_DATA_EMPTY;
    auto guard = std::unique_ptr<avifRWData, decltype(&avifRWDataFree)>(&output, avifRWDataFree);
    if (avifEncoderAddImage(encoder.get(), image.get(), 1, AVIF_ADD_IMAGE_FLAG_SINGLE) != AVIF_RESULT_OK ||
        avifEncoderFinish(encoder.get(), &output) != AVIF_RESULT_OK) {
        throw std::runtime_error("AVIF encode failed");
    }
    return Bytes(std::from_range, std::as_bytes(std::span(output.data, output.size)));
}

export Image decode_avif(std::span<const std::byte> bytes) {
    avif::DecoderPtr decoder(avifDecoderCreate());
    avif::ImagePtr image(avifImageCreateEmpty());
    if (!decoder || !image) {
        throw std::bad_alloc();
    }
    decoder->maxThreads = 1;
    if (avifDecoderReadMemory(
            decoder.get(), image.get(), reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()
        ) != AVIF_RESULT_OK) {
        throw std::runtime_error("AVIF decode failed");
    }
    Image output { Bytes(static_cast<size_t>(image->width) * image->height * 4), image->width, image->height };
    avifRGBImage rgb {};
    avifRGBImageSetDefaults(&rgb, image.get());
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.pixels = reinterpret_cast<uint8_t*>(output.rgba.data());
    rgb.rowBytes = output.width * 4;
    if (avifImageYUVToRGB(image.get(), &rgb) != AVIF_RESULT_OK) {
        throw std::runtime_error("AVIF YUV conversion failed");
    }
    return output;
}
} // namespace splat_transform::codec
