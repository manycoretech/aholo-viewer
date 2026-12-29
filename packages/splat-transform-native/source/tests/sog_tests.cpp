#include <codec/codec.h>
#include <codec/quantization.h>
#include <gpu/context.h>
#include <io/resource.h>
#include <io/sog.h>
#include <io/spz.h>
#include <pipeline/tasks/write.h>
#include <spatial/clustering.h>
#include <utility/random.h>
#include <charconv>
#include <chrono>
#include <functional>
#include <iostream>
#include <numeric>
#include <random>

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
template<typename Action>
void rejects(Action&& action) {
    try {
        action();
    } catch (const std::exception&) {
        return;
    }
    throw std::runtime_error("Invalid SOG input was accepted");
}
io::Bytes json_bytes(const io::Json& meta) {
    const auto text = meta.dump();
    const auto bytes = std::as_bytes(std::span(text));
    return { bytes.begin(), bytes.end() };
}
struct Fixture {
    io::Json meta;
    io::Archive files;
    io::Bytes bundle() const {
        auto archive = this->files;
        archive["meta.json"] = json_bytes(this->meta);
        return io::zip(archive);
    }
};
// Known bytes are authored from the format, independently of SogFile::write.
Fixture fixture(int32_t version, uint32_t degree = 0, size_t palette_count = 1, uint32_t label = 0) {
    std::array<float, 256> scales {}, colors {}, sh;
    for (size_t i = 0; i < sh.size(); ++i) {
        sh[i] = static_cast<float>(i) / 16;
    }
    Fixture result { { { "version", version }, { "count", 4 },
                         { "means", { { "mins", { 0, 0, 0 } }, { "maxs", { 1, 1, 1 } },
                                        { "files", { "means_l.webp", "means_u.webp" } } } },
                         { "scales", { { "codebook", scales }, { "files", { "scales.webp" } } } },
                         { "sh0", { { "codebook", colors }, { "files", { "sh0.webp" } } } } },
        {} };
    constexpr uint8_t ROTATIONS[4][3] { { 128, 128, 128 }, { 255, 128, 128 }, { 128, 1, 128 }, { 128, 128, 192 } };
    constexpr uint8_t OPACITIES[4] { 0, 102, 204, 255 };
    for (const auto name : { "means_l.webp", "means_u.webp", "scales.webp", "sh0.webp", "quats.webp" }) {
        io::Bytes pixels(4 * 4 * 4, std::byte { 0 });
        for (size_t i = 0; i < 4; ++i) {
            pixels[i * 4 + 3] = std::byte { 255 };
            if (std::string_view(name) == "quats.webp") {
                for (size_t c = 0; c < 3; ++c) {
                    pixels[i * 4 + c] = version == 3 ? static_cast<std::byte>(ROTATIONS[i][c]) : std::byte { 128 };
                }
                pixels[i * 4 + 3] = version == 3 ? std::byte { 255 } : std::byte { 252 };
            } else if (std::string_view(name) == "sh0.webp") {
                pixels[i * 4 + 3] = static_cast<std::byte>(OPACITIES[i]);
            }
        }
        result.files[name] = codec::encode_webp(pixels, 4, 4);
    }
    result.meta["quats"] = { { "files", { "quats.webp" } } };
    if (version == 1) {
        result.meta.erase("version");
        result.meta["means"]["shape"] = { 4, 3 };
        result.meta["quats"]["encoding"] = "quaternion_packed";
        result.meta["scales"]["mins"] = result.meta["scales"]["maxs"] = { 0, 0, 0 };
        result.meta["sh0"]["mins"] = { 0, 0, 0, -4 };
        result.meta["sh0"]["maxs"] = { 0, 0, 0, 4 };
    }
    if (degree) {
        const size_t coefficients = version == 1 ? 15 : splat::SH_COUNTS[degree] / 3;
        const auto width = static_cast<uint32_t>(64 * coefficients),
                   height = static_cast<uint32_t>((palette_count + 63) / 64);
        io::Bytes centroids(static_cast<size_t>(width) * height * 4, std::byte { 255 });
        for (size_t j = 0; j < coefficients; ++j) {
            for (size_t c = 0; c < 3; ++c) {
                centroids[(label * coefficients + j) * 4 + c] = static_cast<std::byte>(j * 3 + c + 1);
            }
        }
        io::Bytes labels(4 * 4 * 4, std::byte { 255 });
        for (size_t i = 0; i < 4; ++i) {
            labels[i * 4] = static_cast<std::byte>(label & 255);
            labels[i * 4 + 1] = static_cast<std::byte>((label >> 8) & 255);
            labels[i * 4 + 2] = version == 3 ? static_cast<std::byte>((label >> 16) & 255) : std::byte { 255 };
        }
        result.files["shN_centroids.webp"] = codec::encode_webp(centroids, width, height);
        result.files["shN_labels.webp"] = codec::encode_webp(labels, 4, 4);
        result.meta["shN"] = { { "count", palette_count }, { "bands", degree }, { "codebook", sh },
            { "files", { "shN_centroids.webp", "shN_labels.webp" } } };
        if (version == 1) {
            result.meta["shN"]["shape"] = { 4, splat::SH_COUNTS[degree] };
            result.meta["shN"]["mins"] = 0;
            result.meta["shN"]["maxs"] = 255.0f / 16;
        }
    }
    return result;
}
splat::Splat cloud(uint32_t degree = 0) {
    splat::Splat result(4, degree);
    for (size_t i = 0; i < result.size(); ++i) {
        result.set_mean(i, { static_cast<float>(i), -static_cast<float>(i), static_cast<float>(i) / 2 });
        result.set_scale(i, Eigen::Vector3f::Constant(0.125f));
        result.set_attribute(i, splat::Red, 0.5f);
        result.set_attribute(i, splat::Green, 0.5f);
        result.set_attribute(i, splat::Blue, 0.5f);
        for (size_t c = 0; c < result.sh_count(); ++c) {
            result.set_attribute(i, splat::ShOffset + c, 0.0625f);
        }
        result.set_opacity(i, std::array { 0.0f, 0.25f, 1.0f, 1.5625f }[i]);
        result.set_rotation(i, i == 1 ? Eigen::Quaternionf(0, 1, 0, 0) : Eigen::Quaternionf::Identity());
    }
    return result;
}
void rotation_and_opacity() {
    auto data = cloud();
    require(
        codec::encode_exp_quaternion(data.rotation(0)) ==
            std::array { std::byte { 128 }, std::byte { 128 }, std::byte { 128 } },
        "Identity rotation must encode exactly"
    );
    require(
        codec::encode_exp_quaternion(data.rotation(1)) ==
            std::array { std::byte { 255 }, std::byte { 128 }, std::byte { 128 } },
        "Half-turn rotation has wrong exp-map bytes"
    );
    std::mt19937 random(370);
    std::normal_distribution<float> normal;
    for (size_t i = 0; i < 4096; ++i) {
        Eigen::Quaternionf rotation(normal(random), normal(random), normal(random), normal(random));
        const auto bytes = codec::encode_exp_quaternion(rotation);
        rotation.coeffs() *= -1;
        require(codec::encode_exp_quaternion(rotation) == bytes, "Quaternion sign changed the exp map");
        auto decoded_rotation = codec::decode_exp_quaternion(bytes);
        decoded_rotation.normalize();
        require(
            decoded_rotation.angularDistance(rotation.normalized()) < 0.023f,
            "Exp-map angular error exceeds 1.32 degrees"
        );

        rotation.normalize();
        auto opposite = rotation;
        opposite.coeffs() *= -1;
        const auto packed = codec::encode_quaternion(rotation, true);
        require(codec::encode_quaternion(opposite, true) == packed, "Quaternion sign changed the packed encoding");
        require(
            codec::decode_quaternion(packed).normalized().angularDistance(rotation) < 0.025f,
            "Packed quaternion round trip changed rotation"
        );
        const auto oct = codec::encode_oct_quaternion(rotation);
        require(codec::encode_oct_quaternion(opposite) == oct, "Quaternion sign changed the oct encoding");
        require(
            codec::decode_oct_quaternion(oct).normalized().angularDistance(rotation) < 0.025f,
            "Oct quaternion round trip changed rotation"
        );
    }
    for (uint32_t i = 0; i < 256; ++i) {
        const auto value = static_cast<std::byte>(i);
        const float expected = static_cast<float>(i) * static_cast<float>(i) / (204 * 204);
        require(
            std::abs(codec::decode_sog_opacity(value) - expected) < 3e-7f, "Opacity does not follow the v3 square law"
        );
        require(codec::encode_sog_opacity(expected) == value, "Opacity byte failed to round-trip");
    }
    require(
        codec::encode_sog_opacity(-1) == std::byte { 0 } && codec::encode_sog_opacity(2) == std::byte { 255 },
        "Opacity saturation failed"
    );
}
void readers(const std::filesystem::path& directory) {
    for (int32_t version : { 1, 2, 3 }) {
        for (uint32_t degree = 0; degree <= (version == 3 ? 4u : 3u); ++degree) {
            const auto source = fixture(version, degree, 66, 65);
            const auto fixture_path = directory / "fixture.sog";
            io::write_bytes(fixture_path, source.bundle());
            const auto data = io::read_splat(fixture_path);
            require(data.size() == 4 && data.sh_degree == degree, "SOG reader changed count or SH degree");
            const float opacity = version == 1 ? 1 / (1 + std::exp(-4.0f)) : version == 2 ? 1
                                                                                          : 1.5625f;
            require(
                std::abs(data.opacity(3) - opacity) < 1e-6f, "SOG opacity decoding differs from known bytes"
            );
            require(
                data.mean(0).isZero() && data.scale(0) == Eigen::Vector3f::Ones(),
                "SOG position or scale decoding changed"
            );
            for (size_t c = 0; c < data.sh_count(); ++c) {
                require(
                    data.attribute(0, splat::ShOffset + c) == static_cast<float>(c + 1) / 16,
                    "SOG SH palette channels are reordered"
                );
            }
            const auto full_point = data.get(0);
            for (uint32_t limit = 0; limit <= degree; ++limit) {
                const auto reduced = io::read_splat(fixture_path, limit);
                const auto sh = reduced.get(0).sh;
                require(
                    reduced.sh_degree == limit && sh.size() == 3 + splat::SH_COUNTS[limit] &&
                        std::equal(sh.data(), sh.data() + sh.size(), full_point.sh.data()),
                    "SOG maxShDegree lost the retained SH prefix"
                );
            }
            if (version == 3) {
                require(
                    data.rotation(0).coeffs() == Eigen::Quaternionf::Identity().coeffs(),
                    "V3 identity rotation did not decode exactly"
                );
                require(
                    data.rotation(1).angularDistance(Eigen::Quaternionf(0, 1, 0, 0)) < 1e-6f,
                    "V3 rotation RGB channels are reordered"
                );
                require(
                    data.rotation(2).angularDistance(Eigen::Quaternionf(0, 0, -1, 0)) < 1e-6f,
                    "V3 rotation green channel is ignored"
                );
                const Eigen::Quaternionf expected(
                    Eigen::AngleAxisf(std::numbers::pi_v<float> * 64 / 127, Eigen::Vector3f::UnitZ())
                );
                require(
                    data.rotation(3).angularDistance(expected) < 1e-6f,
                    "V3 exp-map angle differs from known bytes"
                );
            }
        }
    }
    for (const auto label : { 65536u, 262143u }) {
        const auto source = fixture(3, 3, label + 1, label);
        const auto wide_path = directory / "wide.sog";
        io::write_bytes(wide_path, source.bundle());
        const auto data = io::read_splat(wide_path);
        require(data.attribute(0, splat::ShOffset) == 1.0f / 16, "SOG v3 ignored the third label byte");
    }
    auto partial = fixture(3, 3);
    partial.meta["shN"]["count"] = 65;
    const auto partial_path = directory / "partial.sog";
    io::write_bytes(partial_path, partial.bundle());
    const auto decoded = io::read_splat(partial_path);
    require(
        decoded.attribute(0, splat::ShOffset) == 1.0f / 16,
        "SOG reader failed to decode a referenced palette entry"
    );
    const auto source = fixture(3);
    for (const auto& [name, bytes] : source.files) {
        io::write_bytes(directory / name, bytes);
    }
    io::write_bytes(directory / "meta.json", json_bytes(source.meta));
    require(io::read_splat(directory / "meta.json").opacity(3) == 1.5625f, "Unpacked SOG v3 failed");
    io::Archive nested;
    auto nested_meta = source.meta;
    nested_meta["means"]["files"][0] = "../纹理/means_l.webp";
    nested["场景/data/META.JSON"] = json_bytes(nested_meta);
    for (const auto& [name, bytes] : source.files) {
        const auto entry = name == "means_l.webp" ? "场景/纹理/./MEANS_L.WEBP" : "场景/data/" + name;
        nested[entry] = bytes;
    }
    const auto nested_path = directory / "nested.zip";
    io::write_bytes(nested_path, io::zip(nested));
    require(io::read_splat(nested_path).size() == 4, "Nested SOG v3 ZIP resources failed");
}
void writers(const std::filesystem::path& directory) {
    const auto source = cloud();
    constexpr std::array<uint32_t, 3> indices { 3, 1, 0 };
    for (int32_t version : { 2, 3 }) {
        const auto result_path = directory / "result.sog";
        io::SogFile(version).write(result_path, source, indices);
        io::Resources resources(result_path, ".sog");
        const auto& meta = resources.meta;
        require(
            meta.at("version") == version && meta.at("count") == indices.size(),
            "SOG writer lost version or subset count"
        );
        require(
            meta.at("quats").at("files") == io::Json::array({ "quats.webp" }),
            "SOG must reference the quaternion texture"
        );
        require(meta.contains("opacity") == (version == 3), "SOG opacity metadata has the wrong version");
        const auto colors = codec::decode_webp(resources.read("sh0.webp"));
        require(
            colors.rgba[3] == std::byte { 255 } && colors.rgba[11] == std::byte { 0 },
            "Opacity endpoints were not preserved"
        );
        if (version == 3) {
            const auto low = codec::decode_webp(resources.read("means_l.webp"));
            const auto high = codec::decode_webp(resources.read("means_u.webp"));
            const auto scales = codec::decode_webp(resources.read("scales.webp"));
            const auto quats = codec::decode_webp(resources.read("quats.webp"));
            require(
                quats.rgba[4] == std::byte { 255 } && quats.rgba[5] == std::byte { 128 } &&
                    quats.rgba[6] == std::byte { 128 },
                "Exp-map bytes are not in quaternion RGB"
            );
            for (size_t i = 0; i < indices.size(); ++i) {
                require(
                    low.rgba[i * 4 + 3] == std::byte { 255 } && high.rgba[i * 4 + 3] == std::byte { 255 } &&
                        scales.rgba[i * 4 + 3] == std::byte { 255 } && quats.rgba[i * 4 + 3] == std::byte { 255 },
                    "SOG position, scale and rotation textures must have opaque alpha"
                );
            }
            require(meta.at("opacity").at("max") == 1.5625f, "Opacity maximum is not the largest stored value");
        }
        const auto data = io::read_splat(result_path);
        for (size_t i = 0; i < indices.size(); ++i) {
            require(
                (data.mean(i) - source.mean(indices[i])).norm() < 0.001f,
                "SOG writer changed the requested point order"
            );
            require(
                data.rotation(i).angularDistance(source.rotation(indices[i])) < 0.04f,
                "SOG rotation error exceeded tolerance"
            );
        }
        const auto empty_path = directory / "empty.sog";
        io::SogFile(version).write(empty_path, splat::Splat(0, 3), {});
        require(io::read_splat(empty_path).size() == 0, "Empty SOG failed to round-trip");
        const auto identity_path = directory / "identity.sog";
        io::SogFile(version).write(identity_path, source, {});
        require(io::read_splat(identity_path).size() == source.size(), "Empty indices identity SOG write failed");
    }
    auto opaque = source;
    for (size_t i = 0; i < opaque.size(); ++i) {
        opaque.set_opacity(i, 1);
    }
    const auto opaque_path = directory / "opaque.sog";
    io::SogFile(3).write(opaque_path, opaque, indices);
    require(
        !io::Resources(opaque_path, ".sog").meta.contains("opacity"),
        "Unity opacity should omit optional opacity.max"
    );
}
void pipeline_options(const std::filesystem::path& directory) {
    pipeline::TaskContext context;
    context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(cloud()));
    for (const auto extension : { ".sog", ".spz", ".uspz" }) {
        for (int32_t version : { -1, 0, 1, 2, 3, 4, 99 }) {
            const auto path = directory / ("options" + std::string(extension));
            io::Json config { { "input", "source" }, { "output", path }, { "enableMortonSort", false } };
            if (version) {
                config["version"] = version;
            }
            config["compressLevel"] = std::string_view(extension) == ".sog" ? 100 : 1;
            pipeline::WriteTask().exec(config, context);
            if (std::string_view(extension) == ".sog") {
                require(
                    io::Resources(path, ".sog").meta.at("version") == (version == 3 ? 3 : 2),
                    "SOG version did not fall back to v2"
                );
            } else {
                auto bytes = io::read_bytes(path);
                if (bytes[0] == std::byte { 0x1f }) {
                    bytes = codec::gunzip(bytes);
                }
                const auto expected = std::string_view(extension) == ".spz" && version == 4 ? 4u : 3u;
                require(
                    io::ByteReader(bytes).read_at<uint32_t>(4) == expected,
                    "SPZ version fallback or USPZ behavior changed"
                );
            }
            require(io::read_splat(path).size() == 4, "Shared Write options produced an unreadable file");
        }
    }
}
void wide_palette_writer(const std::filesystem::path& directory) {
    // Unique SH values keep one centroid per point, including labels above 65535.
    constexpr size_t COUNT = 65537;
    splat::Splat source(COUNT, 1);
    for (size_t page = 0; page < source.page_count(); ++page) {
        auto chunk = source.pin_write_chunk(page, splat::ColAll, true);
        const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
        const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
        for (size_t local = 0; local < chunk.count(); ++local) {
            const size_t i = chunk.start_row() + local;
            x[local] = 0.0f;
            y[local] = 0.0f;
            z[local] = 0.0f;
            sx[local] = 1.0f;
            sy[local] = 1.0f;
            sz[local] = 1.0f;
            qx[local] = 0.0f;
            qy[local] = 0.0f;
            qz[local] = 0.0f;
            qw[local] = 1.0f;
            alpha[local] = 1.0f;
            r[local] = 0.5f;
            g[local] = 0.5f;
            b[local] = 0.5f;
            const auto sh = chunk.sh_row(local);
            std::ranges::fill(sh, 0.0f);
            sh[0] = static_cast<float>(i & 63);
            sh[1] = static_cast<float>((i >> 6) & 63);
            sh[2] = static_cast<float>(i >> 12);
        }
    }
    constexpr std::array<uint32_t, 2> indices { 65536, 0 };
    const auto wide_path = directory / "wide-output.sog";
    io::SogFile(3, 262145).write(wide_path, source, indices);
    io::Resources resources(wide_path, ".sog");
    require(resources.meta.at("shN").at("count") == COUNT, "SOG v3 palette was truncated to 65536");
    const auto capped_path = directory / "capped.sog";
    io::SogFile(2, 262145).write(capped_path, source, indices);
    require(
        io::Resources(capped_path, ".sog").meta.at("shN").at("count") == 65536,
        "Fixed palette was not clamped to the v2 format limit"
    );
    const auto labels = codec::decode_webp(resources.read("shN_labels.webp"));
    require(
        labels.rgba[0] == std::byte { 0 } && labels.rgba[1] == std::byte { 0 } && labels.rgba[2] == std::byte { 1 },
        "SOG writer discarded the high SH label byte"
    );
    const auto data = io::read_splat(wide_path);
    require(data.size() == indices.size() && data.sh_degree == 1, "Wide SOG v3 palette failed to round-trip");
    for (size_t i = 0; i < data.size(); ++i) {
        for (size_t c = 0; c < 3; ++c) {
            require(
                std::abs(data.attribute(i, splat::ShOffset + c) - source.attribute(indices[i], splat::ShOffset + c)) <
                    0.25f,
                "Wide SOG v3 palette decoded the wrong centroid"
            );
        }
    }
}
void invalid_inputs(const std::filesystem::path& directory) {
    const auto source = fixture(3, 3);
    for (const auto& modify :
        std::vector<std::function<void(Fixture&)>> { [](Fixture& f) { f.meta["version"] = 4; },
            [](Fixture& f) { f.meta["shN"]["bands"] = 5; }, [](Fixture& f) { f.meta["count"] = 17; },
            [](Fixture& f) { f.meta["means"]["files"] = { "means_l.webp" }; },
            [](Fixture& f) { f.meta.erase("quats"); }, [](Fixture& f) { f.meta["quats"]["files"] = io::Json::array(); },
            [](Fixture& f) { f.files["quats.webp"] = codec::encode_webp(io::Bytes(8 * 4 * 4), 8, 4); },
            [](Fixture& f) { f.meta["shN"]["count"] = 0; },
            [](Fixture& f) { f.files["shN_centroids.webp"] = codec::encode_webp(io::Bytes(4), 1, 1); },
            [](Fixture& f) { f.files["scales.webp"] = codec::encode_webp(io::Bytes(8 * 4 * 4), 8, 4); } }) {
        auto broken = source;
        modify(broken);
        const auto broken_path = directory / "broken.sog";
        io::write_bytes(broken_path, broken.bundle());
        rejects([&] { io::read_splat(broken_path, 0); });
    }
    for (int32_t version : { 1, 2 }) {
        const auto legacy_path = directory / "legacy.sog";
        io::write_bytes(legacy_path, fixture(version, 4).bundle());
        rejects([&] { io::read_splat(legacy_path, 0); });
    }
    auto nullable = fixture(3);
    nullable.meta["shN"] = nullptr;
    const auto nullable_path = directory / "nullable.sog";
    io::write_bytes(nullable_path, nullable.bundle());
    require(io::read_splat(nullable_path).size() == 4, "Null optional SH palette should be absent");
}
void palette_weights() {
    auto source = cloud(1);
    for (size_t i = 0; i < source.size(); ++i) {
        source.set_scale(i, { 1, 2, 8 });
        source.set_opacity(i, 2);
    }
    source.set_scale(1, { 8, 0, 2 });
    source.set_opacity(2, 0.5f);
    source.set_opacity(3, 0);
    const auto weights = spatial::sh_palette_weights(source);
    require(
        weights[0] == weights[1] && weights[0] == 2 * weights[2] && weights[3] == 0,
        "SH visibility weights did not preserve flat splats or clamp opacity"
    );
    source.set_scale(2, source.scale(2) * 4);
    const auto scaled = spatial::sh_palette_weights(source);
    require(scaled[0] == scaled[2], "The two largest axes must contribute their area to the quarter power");
    for (size_t i = 0; i < source.size(); ++i) {
        source.set_opacity(i, 0);
    }
    require(
        spatial::sh_palette_weights(source) == std::vector<float>(4, 1.0f),
        "Invisible inputs must use uniform fallback weights"
    );
}

void automatic_palettes(const std::filesystem::path& directory) {
    constexpr size_t rows = 321;
    auto source = std::make_shared<splat::Splat>(rows, 1);
    std::mt19937 random(383);
    std::uniform_real_distribution<float> coefficient(-0.065f, 0.065f);
    {
        auto chunk = source->pin_write_chunk(0, splat::ColAll);
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto alpha = chunk.alpha();
        for (size_t row = 0; row < chunk.count(); ++row) {
            sx[row] = 1.0f;
            sy[row] = 1.0f;
            sz[row] = 1.0f;
            alpha[row] = 0.75f;
            const auto sh = chunk.sh_row(row);
            for (size_t column = 0; column < sh.size(); ++column) {
                sh[column] = coefficient(random);
            }
        }
    }
    pipeline::TaskContext context;
    context.set({ { "output", "source" } }, source);
    const auto path = directory / "auto.sog";
    const io::Json base { { "input", "source" }, { "output", path }, { "enableMortonSort", false } };
    auto write = [&](io::Json config) {
        utility::default_random().seed(383);
        pipeline::WriteTask().exec(config, context);
        return io::Resources(path, ".sog").meta.at("shN").at("count").get<size_t>();
    };
    const auto automatic = write(base);
    require(automatic < rows && automatic % 64 == 0, "Default e-means search did not shrink the palette");
    auto config = base;
    config["paletteSize"] = 0;
    config["colorError"] = 5.0;
    require(write(config) == automatic, "Zero and omitted paletteSize or default colorError disagree");
    for (const double invalid :
        { 0.0, -1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN() }) {
        config["colorError"] = invalid;
        require(write(config) == automatic, "Invalid colorError did not use 5");
    }
    config["colorError"] = 1e-9;
    require(write(config) == rows, "Tight target should store each point when no smaller palette meets it");
    config["paletteSize"] = 7;
    require(write(config) == 7, "Fixed paletteSize must override colorError");
    const auto data = io::read_splat(path);
    require(data.size() == rows && data.sh_degree == 1, "SOG palette mode broke readback");
}

void weighted_palette_growth() {
    splat::Splat source(4800, 1);
    std::mt19937 random(383);
    std::uniform_real_distribution<float> coefficient(-1, 1);
    {
        auto chunk = source.pin_write_chunk(0, splat::ColAll);
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto alpha = chunk.alpha();
        for (size_t row = 0; row < chunk.count(); ++row) {
            sx[row] = 1.0f;
            sy[row] = 1.0f;
            sz[row] = 1.0f;
            alpha[row] = row % 2 ? 1.0f : 0.1f;
            const auto sh = chunk.sh_row(row);
            for (size_t column = 0; column < sh.size(); ++column) {
                sh[column] = coefficient(random);
            }
        }
    }
    utility::default_random().seed(383);
    constexpr size_t limit = 4224;
    const auto trained = spatial::cluster_sh_to_color_error(source, limit, 1e-9);
    require(
        trained.centroids.rows() == limit && trained.labels.size() == source.size(),
        "e-means did not grow past 4096 to the palette limit"
    );
    const spatial::FeatureView features(source);
    Eigen::MatrixXd sums = Eigen::MatrixXd::Zero(limit, features.dimensions());
    std::vector<double> mass(limit);
    const auto chunk = source.pin_read_chunk(0, splat::ColHot);
    const auto feat_chunk = features.pin_chunk(0);
    const auto alpha = chunk.alpha();
    for (size_t row = 0; row < source.size(); ++row) {
        const auto label = trained.labels[row];
        require(label < limit, "e-means returned an invalid label");
        const double weight = alpha[row];
        mass[label] += weight;
        for (size_t column = 0; column < features.dimensions(); ++column) {
            sums(label, column) += weight * feat_chunk(row, column);
        }
    }
    for (size_t entry = 0; entry < limit; ++entry) {
        if (mass[entry] > 0) {
            require(
                (trained.centroids.row(entry).cast<double>() - sums.row(entry) / mass[entry]).cwiseAbs().maxCoeff() <
                    1e-5,
                "Closing centroids do not match their weighted members"
            );
        }
    }
}

void gpu_writers(const std::filesystem::path& directory, uint32_t device_index) {
    gpu::select_device(device_index);
    for (uint32_t degree : { 1u, 2u, 3u, 4u }) {
        const auto source = cloud(degree);
        constexpr std::array<uint32_t, 4> indices { 3, 2, 1, 0 };
        for (int32_t version : { 2, 3 }) {
            const auto sh_path = directory / "sh.sog";
            io::SogFile(version, version == 3 ? 262144 : 65536).write(sh_path, source, indices);
            const auto data = io::read_splat(sh_path);
            require(data.sh_degree == std::min(degree, version == 3 ? 4u : 3u), "Unexpected SOG output degree");
            require(
                io::Resources(sh_path, ".sog").meta.at("shN").at("count") == source.size(),
                "SOG palette count must describe the actual centroids"
            );
            for (size_t i = 0; i < data.size(); ++i) {
                for (size_t c = 0; c < data.sh_count(); ++c) {
                    require(
                        std::abs(data.attribute(i, splat::ShOffset + c) - 0.0625f) < 1e-5f,
                        "SOG SH export changed a constant coefficient"
                    );
                }
            }
            pipeline::TaskContext context;
            context.set({ { "output", "source" } }, std::make_shared<splat::Splat>(source));
            const auto path = directory / "palette.sog";
            pipeline::WriteTask().exec(
                { { "input", "source" }, { "output", path }, { "version", version }, { "paletteSize", 2 } }, context
            );
            require(
                io::Resources(path, ".sog").meta.at("shN").at("count") == 2,
                "Write did not forward paletteSize"
            );
        }
    }
}
} // namespace
int main(int argc, char** argv) {
    gpu::DeviceGuard device_guard;
    const auto directory = std::filesystem::temp_directory_path() /
                           ("sog-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(this->path, error);
        }
    } cleanup { directory };
    try {
        bool gpu_tests = false;
        bool large_tests = false;
        uint32_t device_index = 0;
        for (int32_t i = 1; i < argc; ++i) {
            const std::string_view argument(argv[i]);
            if (argument == "--gpu") {
                gpu_tests = true;
                if (i + 1 < argc && argv[i + 1][0] != '-') {
                    const std::string_view value(argv[++i]);
                    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), device_index);
                    if (error != std::errc {} || end != value.data() + value.size()) {
                        throw std::runtime_error("Expected a nonnegative GPU device index after --gpu");
                    }
                }
            } else if (argument == "--large") {
                large_tests = true;
            } else {
                throw std::runtime_error("Usage: splat_transform_sog_tests [--gpu [INDEX]] [--large]");
            }
        }
        if (large_tests && !gpu_tests) {
            throw std::runtime_error("Usage: splat_transform_sog_tests [--gpu [INDEX]] [--large]");
        }
        if (gpu_tests) {
            gpu_writers(directory, device_index);
            automatic_palettes(directory);
            weighted_palette_growth();
            if (large_tests) {
                wide_palette_writer(directory);
            }
        } else {
            palette_weights();
            rotation_and_opacity();
            readers(directory);
            writers(directory);
            pipeline_options(directory);
            invalid_inputs(directory);
        }
        std::cout << "SOG format contracts passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
