#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#undef ERROR
#undef DELETE
#undef interface
#undef near
#undef far
#undef small
#endif

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.splat;
import splat_transform.spatial;
import splat_transform.io;
import splat_transform.pipeline;

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void coefficient_ownership() {
    for (size_t size : { 0u, 3u, 12u, 27u, 48u }) {
        splat::ShCoefficients original(size);
        for (size_t i = 0; i < size; ++i) {
            original[i] = static_cast<float>(i + 1);
        }
        auto copy = original;
        if (size) {
            copy[0] = -1;
            require(original[0] == 1, "SH copy aliases its source");
        }
        auto moved = std::move(original);
        require(original.size() == 0 && moved.size() == size, "SH move did not transfer ownership");
        for (size_t i = 0; i < size; ++i) {
            require(moved[i] == static_cast<float>(i + 1), "SH move corrupted coefficients");
        }
        moved.resize(3);
        moved.resize(48);
        for (size_t i = 0; i < 48; ++i) {
            require(
                moved[i] == (i < std::min(size, static_cast<size_t>(3)) ? static_cast<float>(i + 1) : 0.0f),
                "SH resize did not preserve/zero bands"
            );
        }
        splat::ShCoefficients rgb(3);
        rgb[0] = 9;
        moved.swap(rgb);
        require(moved.size() == 3 && moved[0] == 9 && rgb.size() == 48, "Inline/heap SH swap failed");
        original = std::move(rgb);
        copy = original;
        require(original.size() == 48 && rgb.size() == 0 && copy.size() == 48, "SH assignment lost ownership");
    }
}
void context_ownership() {
    pipeline::TaskContext context;
    const io::Json input { { "input", "source" } };
    auto initial = std::make_shared<splat::Splat>(3, 3);
    for (size_t i = 0; i < initial->size(); ++i) {
        initial->set_mean(i, Eigen::Vector3f(static_cast<float>(i + 1), 0.5f, -0.5f));
        initial->set_attribute(i, splat::Red, 0.25f * static_cast<float>(i + 1));
        initial->set_attribute(i, splat::ShOffset, 0.125f * static_cast<float>(i + 1));
    }
    context.set({ { "output", "source" } }, std::move(initial));
    const auto original_hot = context.splat_ptr(input)->partition_identity(0);
    const auto original_shape = context.splat_ptr(input)->partition_identity(1);
    const auto original_color = context.splat_ptr(input)->partition_identity(2);
    const auto original_sh = context.splat_ptr(input)->partition_identity(3);
    require(
        original_hot != 0 && original_shape != 0 && original_color != 0 && original_sh != 0,
        "Splat partitions must expose non-zero page identities"
    );

    auto retained = context.take_splat({ { "input", "source" }, { "output", "copy" } });
    require(
        retained.partition_identity(0) == original_hot && retained.partition_identity(3) == original_sh &&
            context.splat_ptr(input)->size() == 3,
        "Retained task input did not share storage via zero-copy COW"
    );
    retained.set_mean(0, Eigen::Vector3f(42.0f, 0.0f, 0.0f));
    require(
        retained.partition_identity(0) != original_hot && retained.partition_identity(3) == original_sh &&
            context.splat_ptr(input)->partition_identity(0) == original_hot &&
            context.splat_ptr(input)->mean(0).x() == 1.0f,
        "Mutating a retained COW copy affected its source or split untouched partitions"
    );

    auto alias = context.splat_ptr(input);
    auto aliased = context.take_splat({ { "input", "source" }, { "output", "source" } });
    require(
        aliased.partition_identity(0) == original_hot && alias->size() == 3,
        "Aliased task input was consumed instead of COW-shared"
    );
    aliased.set_mean(0, Eigen::Vector3f(-9.0f, 0.0f, 0.0f));
    require(
        aliased.partition_identity(0) != original_hot && alias->mean(0).x() == 1.0f,
        "Mutating an aliased COW copy affected the live alias"
    );
    alias.reset();

    context.begin_task(io::Json::array({ "source" }));
    auto consumed = context.take_splat({ { "input", "source" }, { "output", "result" } });
    require(
        consumed.partition_identity(0) == original_hot && consumed.partition_identity(3) == original_sh,
        "Released task input was copied"
    );
    context.set({ { "output", "result" } }, std::make_shared<splat::Splat>(std::move(consumed)));
    context.finish_task();

    auto replacement = context.take_splat({ { "input", "result" }, { "output", "result" } });
    require(
        replacement.partition_identity(0) == original_hot && replacement.partition_identity(3) == original_sh,
        "Replacement task input was copied"
    );

    // Identity rvalue selection preserves all partition identities zero-copy.
    const std::array<uint32_t, 3> identity_indices { 0, 1, 2 };
    auto identity_selected = std::move(replacement).select(identity_indices);
    require(
        identity_selected.size() == 3 && identity_selected.partition_identity(0) == original_hot &&
            identity_selected.partition_identity(3) == original_sh,
        "Identity rvalue selection copied partition storage"
    );

    // Single-input combine preserves partition identities zero-copy.
    {
        std::vector<splat::Splat> single;
        single.push_back(std::move(identity_selected));
        auto single_combined = splat::combine(std::move(single));
        require(
            single_combined.size() == 3 && single_combined.partition_identity(0) == original_hot &&
                single_combined.partition_identity(3) == original_sh,
            "Single-part combine copied partition storage"
        );
        identity_selected = std::move(single_combined);
    }

    const std::array<uint32_t, 2> indices { 0, 2 };
    const float last_sh0 = identity_selected.attribute(2, splat::ShOffset);
    auto selected = std::move(identity_selected).select(indices);
    require(
        selected.size() == 2 && selected.attribute(1, splat::ShOffset) == last_sh0,
        "Selection lost Gaussian attributes"
    );

    // Full-page-aligned combine splices full pages zero-copy when SH degree matches.
    {
        splat::Splat full_page(splat::Splat::PAGE_ROWS, 3);
        full_page.set_mean(0, Eigen::Vector3f(7.0f, 8.0f, 9.0f));
        full_page.set_attribute(0, splat::ShOffset, 0.75f);
        const auto full_hot = full_page.partition_identity(0);
        const auto full_sh = full_page.partition_identity(3);
        std::vector<splat::Splat> aligned_parts;
        aligned_parts.push_back(std::move(full_page));
        aligned_parts.emplace_back(2, 3);
        auto aligned_combined = splat::combine(std::move(aligned_parts));
        require(
            aligned_combined.size() == splat::Splat::PAGE_ROWS + 2 && aligned_combined.sh_degree == 3 &&
                aligned_combined.partition_identity(0) == full_hot && aligned_combined.partition_identity(3) == full_sh,
            "Page-aligned combine did not splice full pages zero-copy"
        );
    }

    std::vector<splat::Splat> parts;
    parts.push_back(std::move(selected));
    parts.emplace_back(1, 1);
    auto combined = splat::combine(std::move(parts));
    require(
        combined.size() == 3 && combined.sh_degree == 3 && combined.attribute(1, splat::ShOffset) == last_sh0,
        "Combine lost SH values or degree"
    );
    require(
        combined.block_offsets == std::vector<size_t> { 0, 2 } && combined.block_counts == std::vector<size_t> { 2, 1 },
        "Combine lost input block metadata"
    );
    for (size_t i = 9; i < combined.sh_count(); ++i) {
        require(combined.attribute(2, splat::ShOffset + i) == 0, "Combine did not zero additional SH bands");
    }

    // limit_sh_degree(0) drops the cold SH partition in O(1) while preserving Hot/Shape/Color identities.
    const auto combined_hot = combined.partition_identity(0);
    const auto combined_shape = combined.partition_identity(1);
    const auto combined_color = combined.partition_identity(2);
    require(combined.partition_identity(3) != 0 && combined.table().partition_count() == 4, "SH3 missing cold partition");
    auto truncated_sh1 = combined;
    truncated_sh1.limit_sh_degree(1);
    require(
        truncated_sh1.sh_degree == 1 && truncated_sh1.partition_identity(0) == combined_hot &&
            truncated_sh1.partition_identity(1) == combined_shape &&
            truncated_sh1.partition_identity(2) == combined_color &&
            truncated_sh1.attribute(1, splat::ShOffset) == last_sh0,
        "Partial SH truncation copied base partitions or corrupted retained SH coefficients"
    );
    combined.limit_sh_degree(0);
    require(
        combined.sh_degree == 0 && combined.table().partition_count() == 3 &&
            combined.partition_identity(0) == combined_hot && combined.partition_identity(1) == combined_shape &&
            combined.partition_identity(2) == combined_color && combined.partition_identity(3) == 0,
        "limit_sh_degree(0) did not drop the cold SH partition in O(1)"
    );
}
void native_rotation() {
    splat::Splat cloud(1, 1);
    splat::ShCoefficients sh(3 + cloud.sh_count());
    for (size_t i = 0; i < sh.size(); ++i) {
        sh[i] = static_cast<float>(i + 1);
    }
    {
        auto chunk = cloud.pin_write_chunk(0, splat::ColColor | splat::ColSH);
        chunk.red()[0] = sh[0];
        chunk.green()[0] = sh[1];
        chunk.blue()[0] = sh[2];
        auto rest = chunk.sh_row(0);
        for (size_t i = 0; i < rest.size(); ++i) {
            rest[i] = sh[3 + i];
        }
    }
    Eigen::Matrix3f rotation;
    rotation << 0, -1, 0, 1, 0, 0, 0, 0, 1;
    const spatial::ShRotation sh_rotation(rotation);
    sh_rotation.apply(sh);
    sh_rotation.apply(cloud);
    for (size_t c = 0; c < 3; ++c) {
        require(sh[c] == static_cast<float>(c + 1), "SH rotation changed DC color");
        require(
            sh[3 + c] == static_cast<float>(10 + c) && sh[6 + c] == static_cast<float>(7 + c) &&
                sh[9 + c] == -static_cast<float>(4 + c),
            "SH rotation changed native coefficient/channel order"
        );
        require(
            cloud.attribute(0, splat::Red + c) == static_cast<float>(c + 1) &&
                cloud.attribute(0, splat::ShOffset + c) == static_cast<float>(10 + c) &&
                cloud.attribute(0, splat::ShOffset + 3 + c) == static_cast<float>(7 + c) &&
                cloud.attribute(0, splat::ShOffset + 6 + c) == -static_cast<float>(4 + c),
            "Splat SH rotation disagreed with native coefficient/channel order"
        );
    }
    const splat::AttributeView view(cloud, splat::ShOffset);
    require(view[0] == sh[3], "AttributeView returned wrong SH coefficient");
    {
        splat::Splat dynamic_cloud(6, 0);
        for (size_t i = 0; i < dynamic_cloud.size(); ++i) {
            dynamic_cloud.set_attribute(i, splat::X, static_cast<float>(i + 1));
        }
        const splat::AttributeView dynamic_view(dynamic_cloud, splat::X);
        require(dynamic_view.size() == 6, "AttributeView initial size mismatch");
        dynamic_cloud.resize(3);
        require(dynamic_view.size() == 3, "AttributeView did not track backing Splat shrink");
        std::array<float, 4> buf {};
        dynamic_view.copy_range(0, 3, std::span(buf).first(3));
        require(buf[0] == 1.0f && buf[2] == 3.0f, "AttributeView copy_range returned wrong values after shrink");
        bool threw = false;
        try {
            dynamic_view.copy_range(1, 3, buf);
        } catch (const std::out_of_range&) {
            threw = true;
        }
        require(threw, "AttributeView copy_range allowed read past shrunk Splat size");
    }
    const auto chunk_a = cloud.pin_read_chunk(0, splat::ColAll);
    const auto chunk_b = cloud.pin_read_chunk(0, splat::ColAll);
    require(
        chunk_a.x().data() == chunk_b.x().data() && chunk_a.scale_x().data() == chunk_b.scale_x().data() &&
            chunk_a.red().data() == chunk_b.red().data() && chunk_a.sh_rest().data() == chunk_b.sh_rest().data() &&
            chunk_a.sh_row(0).data() == chunk_a.sh_rest().data(),
        "pin_read_chunk created a copy instead of returning zero-copy L1 spans"
    );
}
void gaussian_rotation() {
    splat::Gaussian gaussian;
    require(gaussian.rotation.coeffs() == Eigen::Vector4f(0, 0, 0, 1), "Default Gaussian rotation must be identity");
    const splat::Splat defaults(2, 0);
    for (size_t i = 0; i < defaults.size(); ++i) {
        require(
            defaults.rotation(i).coeffs() == Eigen::Vector4f(0, 0, 0, 1) &&
                defaults.get(i).rotation.coeffs() == Eigen::Vector4f(0, 0, 0, 1),
            "Default Splat rotation must be identity"
        );
    }
    gaussian.rotation.coeffs().setZero();
    gaussian.rotation.normalize();
    require(gaussian.rotation.coeffs().isZero(), "Zero rotation must remain zero");

    gaussian.rotation = Eigen::Quaternionf(4, 1, 2, 3);
    const auto& view = gaussian;
    for (size_t c = 0; c < 4; ++c) {
        require(
            view.attribute(splat::QuatX + c) == static_cast<float>(c + 1), "Rotation attributes changed xyzw order"
        );
        gaussian.attribute(splat::QuatX + c) = -static_cast<float>(c + 1);
    }
    require(
        gaussian.rotation.x() == -1 && gaussian.rotation.y() == -2 && gaussian.rotation.z() == -3 &&
            gaussian.rotation.w() == -4,
        "Rotation attribute writes do not update the quaternion"
    );

    gaussian.rotation = Eigen::Quaternionf(-4, 3, 0, 0);
    gaussian.rotation.normalize();
    require(
        gaussian.rotation.coeffs().isApprox(Eigen::Vector4f(0.6f, 0, 0, -0.8f)),
        "Rotation normalization changed unit length or component signs"
    );
    gaussian.scale = Eigen::Vector3f(1, 2, 3);
    const auto covariance = gaussian.covariance();
    const auto bounds = gaussian.bounding_box();
    gaussian.rotation.coeffs() *= -1;
    require(gaussian.covariance().isApprox(covariance, 1e-6f), "Quaternion sign changed covariance");
    const auto opposite_bounds = gaussian.bounding_box();
    require(
        opposite_bounds.min().isApprox(bounds.min(), 1e-6f) && opposite_bounds.max().isApprox(bounds.max(), 1e-6f),
        "Quaternion sign changed Gaussian bounds"
    );
    splat::Gaussian restored;
    restored.set_covariance(covariance);
    require(restored.covariance().isApprox(covariance, 1e-5f), "Quaternion covariance round trip changed geometry");
}
void formats() {
    const auto dir =
        std::filesystem::temp_directory_path() /
        ("splat-formats-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(this->dir, error);
        }
    } cleanup { dir };
    splat::Splat source(7, 4);
    std::vector<uint32_t> indices(source.size());
    std::iota(indices.begin(), indices.end(), 0);
    for (size_t i = 0; i < source.size(); ++i) {
        splat::Gaussian gaussian = source.get(i);
        gaussian.mean = Eigen::Vector3f(static_cast<float>(i), static_cast<float>(i) / 4, -static_cast<float>(i));
        gaussian.scale.setConstant(0.125f);
        gaussian.rotation = Eigen::Quaternionf(-static_cast<float>(i + 1), 1, 2, 3).normalized();
        gaussian.opacity = 0.75f;
        for (size_t c = 0; c < gaussian.sh.size(); ++c) {
            gaussian.sh[c] = static_cast<float>(std::sin(i + c) / 4);
        }
        source.set(i, gaussian);
    }
    for (const auto extension : { ".ply", ".spz", ".uspz", ".esz" }) {
        for (bool variant : { false, true }) {
            auto file = io::create_file(
                extension, { .version = variant ? 4 : 3, .high_precision = variant }, io::FileOperation::Write
            );
            const auto path = dir / (std::string(variant ? "var1" : "var0") + extension);
            file->write(path, source, indices);
            const auto full = file->read(path);
            const auto expected_degree = std::string_view(extension) == ".ply" ||
                                                 (std::string_view(extension) == ".spz" && variant)
                                             ? 4u
                                             : 3u;
            require(full.sh_degree == expected_degree && file->max_sh_degree() == expected_degree, "File SH capability disagrees with the encoded degree");
            for (size_t i = 0; i < source.size(); ++i) {
                require(
                    full.rotation(i).angularDistance(source.rotation(i)) < 0.025f,
                    "Format changed a negative-w rotation"
                );
            }
            for (uint32_t degree = 0; degree <= expected_degree; ++degree) {
                const auto limited = file->read(path, degree);
                require(limited.sh_degree == degree && limited.size() == source.size(), "Format ignored maxShDegree");
                for (size_t i = 0; i < limited.size(); ++i) {
                    require(
                        limited.get(i).sh.size() == splat::SH_COUNTS[degree] + 3,
                        "Format allocated discarded SH bands"
                    );
                    for (size_t c = 0; c < limited.attribute_count(); ++c) {
                        require(
                            limited.attribute(i, c) == full.attribute(i, c),
                            "Limited SH decode changed retained attributes"
                        );
                    }
                }
            }
        }
    }
    bool rejected = false;
    try {
        io::KsplatFile().write(dir / "readonly.ksplat", source, indices);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "Read-only format accepted a write");
    require(io::create_file(".PLY")->name() == "PLY", "Format registry is case sensitive");
    rejected = false;
    try {
        pipeline::create_task("not-a-task");
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    require(rejected, "Task registry accepted an unknown task");
}
void packed_ply_fields() {
    const auto path =
        std::filesystem::temp_directory_path() /
        ("splat-packed-ply-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ply");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove(this->path, error);
        }
    } cleanup { path };
    std::string header = "ply\nformat binary_little_endian 1.0\nelement chunk 1\n";
    io::Bytes payload;
    for (const auto* name : { "x", "y", "z", "scale_x", "scale_y", "scale_z", "r", "g", "b" }) {
        header += "property float min_" + std::string(name) + "\nproperty float max_" + name + '\n';
        io::append(payload, 0.0f);
        io::append(payload, 1.0f);
    }
    header += "element vertex 1\nproperty uint packed_position\nproperty uint packed_rotation\nproperty uint "
              "packed_scale\nproperty uint packed_color\nelement sh 1\n";
    for (const uint32_t field : { 0xa5a5a5a5u, 0xe0080201u, 0x12345678u, 0x89abcdefu }) {
        io::append(payload, field);
    }
    for (uint8_t field = 0; field < 72; ++field) {
        header += "property uchar f_rest_" + std::to_string(field) + '\n';
        io::append(payload, field);
    }
    header += "end_header\n";
    const auto header_bytes = std::as_bytes(std::span(header));
    io::Bytes bytes(header_bytes.begin(), header_bytes.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    io::write_bytes(path, bytes);
    const auto decoded = io::PlyFile().read(path, 0);
    const auto point = decoded.get(0);
    require(point.mean.z() == static_cast<float>(0xa5a5a5a5u & 2047) / 2047, "Packed PLY position lost integer bits");
    require(
        point.opacity == 239.0f / 255 && point.sh[0] == 137.0f / 255 && point.sh[2] == 205.0f / 255,
        "Packed PLY color lost integer bits"
    );
    const auto full = io::PlyFile().read(path);
    require(full.sh_degree == 4, "Packed PLY lost SH4");
    for (size_t field = 0; field < 72; ++field) {
        const auto band_channel = (field % 24) * 3 + field / 24;
        require(std::abs(full.attribute(0, splat::ShOffset + band_channel) - (field * 8.0f / 255 - 4)) < 1e-6f, "Packed PLY changed the SH4 channel order");
    }
}
void float_ply_layouts() {
    const auto path =
        std::filesystem::temp_directory_path() /
        ("splat-ply-layouts-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".PLY");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove(this->path, error);
        }
    } cleanup { path };
    const std::array<std::string, 14> fields { "x", "y", "z", "scale_0", "scale_1", "scale_2", "rot_1", "rot_2",
        "rot_3", "rot_0", "f_dc_0", "f_dc_1", "f_dc_2", "opacity" };
    const auto make_file = [&](size_t count, uint32_t degree, bool native_endian, bool mixed) {
        const bool little = native_endian == (std::endian::native == std::endian::little);
        std::string header = "ply\nformat binary_" + std::string(little ? "little" : "big") +
                             "_endian 1.0\nelement vertex " + std::to_string(count) + '\n';
        // Deliberately reorder the fields and keep an unused property in every
        // record. The big-endian/mixed files exercise the generic decoder.
        std::vector<std::string> names(fields.rbegin(), fields.rend());
        for (size_t i = 0; i < splat::SH_COUNTS[degree]; ++i) {
            names.push_back("f_rest_" + std::to_string(i));
        }
        for (const auto& name : names) {
            header += "property " + std::string(mixed && name == "x" ? "double " : "float ") + name + '\n';
        }
        header += "property " + std::string(mixed ? "uchar" : "float") + " ignored\nend_header\n";
        const auto header_bytes = std::as_bytes(std::span(header));
        io::Bytes bytes(header_bytes.begin(), header_bytes.end());
        const auto append_value = [&]<typename T>(T value) {
            auto data = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
            if (little != (std::endian::native == std::endian::little)) {
                std::ranges::reverse(data);
            }
            bytes.insert(bytes.end(), data.begin(), data.end());
        };
        for (size_t row = 0; row < count; ++row) {
            for (size_t c = 0; c < names.size(); ++c) {
                const float value = static_cast<float>(static_cast<int32_t>((row * 7 + c * 11) % 97) - 48) / 32;
                if (mixed && names[c] == "x") {
                    append_value(static_cast<double>(value));
                } else {
                    append_value(value);
                }
            }
            if (mixed) {
                append_value(static_cast<uint8_t>(17));
            } else {
                append_value(17.0f);
            }
        }
        return bytes;
    };
    for (uint32_t degree : { 0u, 1u, 2u, 3u, 4u }) {
        const size_t count = degree == 3 ? 65537 : 13;
        const auto fast_bytes = make_file(count, degree, true, false);
        const auto opposite = make_file(count, degree, false, false);
        const auto mixed = make_file(count, degree, true, true);
        for (uint32_t retained : { 0u, degree }) {
            io::write_bytes(path, fast_bytes);
            const auto fast = io::PlyFile().read(path, retained);
            for (const auto* generic_bytes : { &fast_bytes, &opposite, &mixed }) {
                io::write_bytes(path, *generic_bytes);
                const auto generic = io::PlyFile().read(path, retained);
                const auto streamed = io::read_splat(path, retained);
                require(
                    fast.size() == generic.size() && fast.sh_degree == generic.sh_degree,
                    "Fast PLY layout changed shape"
                );
                require(
                    streamed.size() == fast.size() && streamed.sh_degree == fast.sh_degree,
                    "Streamed PLY layout changed shape"
                );
                for (size_t page = 0; page < fast.page_count(); ++page) {
                    const auto fast_chunk = fast.pin_read_chunk(page);
                    const auto generic_chunk = generic.pin_read_chunk(page);
                    const auto streamed_chunk = streamed.pin_read_chunk(page);
                    for (size_t row = 0; row < fast_chunk.count(); ++row) {
                        for (size_t c = 0; c < fast.attribute_count(); ++c) {
                            require(
                                fast_chunk.attribute(row, c) == generic_chunk.attribute(row, c),
                                "Fast PLY decode differs from generic numeric conversion"
                            );
                            require(
                                streamed_chunk.attribute(row, c) == generic_chunk.attribute(row, c),
                                "Streamed PLY decode differs from direct PlyFile decode"
                            );
                        }
                    }
                }
            }
        }
        bool rejected = false;
        io::write_bytes(path, std::span(fast_bytes).first(fast_bytes.size() - 1));
        try {
            io::PlyFile().read(path, degree);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "Fast PLY decoder accepted a truncated record");
        rejected = false;
        try {
            io::read_splat(path, degree);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected, "Streamed PLY decoder accepted a truncated record");
    }
}
#ifdef _WIN32
void no_static_gpu_dll_imports() {
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    require(base != nullptr, "Failed to locate current module base");
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    require(dos->e_magic == IMAGE_DOS_SIGNATURE, "Invalid PE DOS header");
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    require(nt->Signature == IMAGE_NT_SIGNATURE, "Invalid PE NT header");
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) {
        return;
    }
    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const auto dll = utility::lower(std::string_view(reinterpret_cast<const char*>(base + desc->Name)));
        require(
            dll != "d3d12.dll" && dll != "dxgi.dll" && dll != "vulkan-1.dll",
            "Executable statically imports a GPU runtime DLL (d3d12.dll, dxgi.dll, or vulkan-1.dll)"
        );
    }
}
#endif
} // namespace
int main() {
    try {
#ifdef _WIN32
        no_static_gpu_dll_imports();
#endif
        coefficient_ownership();
        context_ownership();
        native_rotation();
        gaussian_rotation();
        formats();
        packed_ply_fields();
        float_ply_layouts();
        std::cout << "Abstraction contracts passed; sizeof(Gaussian)=" << sizeof(splat::Gaussian) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
