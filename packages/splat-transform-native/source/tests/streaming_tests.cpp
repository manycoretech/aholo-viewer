#include "io/ca_probe.h"
#include "io/file_stream.h"
#include "io/stream_reader.h"
#include <codec/codec.h>
#include <codec/compression_stream.h>
#include <io/esz.h>
#include <io/ply.h>
#include <io/splat.h>
#include <io/spz.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numeric>
#include <utility>

using namespace splat_transform;
namespace {
void require(bool value, const char* message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}
template<typename F>
void rejects(F&& operation) {
    bool rejected = false;
    try {
        operation();
    } catch (const std::exception&) {
        rejected = true;
    }
    require(rejected, "Truncated stream was accepted");
}
void same(const splat::Splat& left, const splat::Splat& right) {
    require(left.size() == right.size() && left.sh_degree == right.sh_degree, "Stream changed splat shape");
    for (size_t page = 0; page < left.page_count(); ++page) {
        const auto a = left.pin_read_chunk(page);
        const auto b = right.pin_read_chunk(page);
        for (size_t i = 0; i < a.count(); ++i) {
            for (size_t c = 0; c < left.attribute_count(); ++c) {
                require(
                    std::bit_cast<uint32_t>(a.attribute(i, c)) == std::bit_cast<uint32_t>(b.attribute(i, c)),
                    "File and memory decoders differ"
                );
            }
        }
    }
}
void file_backends(const std::filesystem::path& directory) {
    io::Bytes expected(1024 * 1024 + 37);
    for (size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<std::byte>(i * 97 + i / 251);
    }
    const auto path = directory / u8"流式输入输出.bin";
    {
        io::FileStream opened(path, io::FileStream::Access::Write);
        io::FileStream file = std::move(opened);
        require(opened.size() == 0, "Moved-from file stream kept length");
        file.write(std::span(expected).first(13));
        file.write(std::span(expected).subspan(13));
        expected[7] ^= std::byte { 0x5a };
        file.seek(7);
        file.write(std::span(expected).subspan(7, 1));
        require(file.size() == expected.size(), "Backpatch truncated output length");
        file.close();
    }
    io::FileStream opened(path, io::FileStream::Access::Read);
    io::FileStream file(path, io::FileStream::Access::Read);
    file = std::move(opened);
    require(opened.size() == 0, "Moved-from file reader kept length");
    require(file.size() == expected.size(), "Native file size changed");
    io::Bytes actual(expected.size() + 17);
    require(file.read(std::span(actual).first(3)) == 3, "Short file read changed");
    require(file.read(std::span(actual).subspan(3)) == expected.size() - 3, "Final partial file read changed");
    require(file.read(actual) == 0, "File EOF changed");
    require(std::equal(expected.begin(), expected.end(), actual.begin()), "Native file bytes changed");
    file.close();
}
void linux_ca_probing(const std::filesystem::path& directory) {
    require(
        io::default_linux_ca_files.size() == 7 &&
            io::default_linux_ca_files[0] == "/etc/ssl/certs/ca-certificates.crt" &&
            io::default_linux_ca_files[1] == "/etc/pki/tls/certs/ca-bundle.crt" &&
            io::default_linux_ca_files[2] == "/etc/ssl/ca-bundle.pem" &&
            io::default_linux_ca_files[3] == "/etc/pki/tls/cacert.pem" &&
            io::default_linux_ca_files[4] == "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem" &&
            io::default_linux_ca_files[5] == "/etc/ssl/cert.pem" &&
            io::default_linux_ca_files[6] == "/etc/ssl/certs/ca-bundle.crt",
        "Default Linux CA file candidates changed"
    );
    require(
        io::default_linux_ca_dirs.size() == 3 && io::default_linux_ca_dirs[0] == "/etc/ssl/certs" &&
            io::default_linux_ca_dirs[1] == "/etc/pki/tls/certs" &&
            io::default_linux_ca_dirs[2] == "/system/etc/security/cacerts",
        "Default Linux CA directory candidates changed"
    );

    struct ScopedCandidates {
        std::filesystem::path root;
        std::vector<std::string> file_storage;
        std::vector<std::string_view> files;
        std::vector<std::string> dir_storage;
        std::vector<std::string_view> dirs;

        explicit ScopedCandidates(const std::filesystem::path& base) : root(base) {
            std::filesystem::create_directories(this->root);
            this->file_storage.reserve(io::default_linux_ca_files.size());
            for (const std::string_view entry : io::default_linux_ca_files) {
                this->file_storage.push_back(io::path_utf8(this->root / entry.substr(1)));
            }
            for (const auto& entry : this->file_storage) {
                this->files.emplace_back(entry);
            }
            this->dir_storage.reserve(io::default_linux_ca_dirs.size());
            for (const std::string_view entry : io::default_linux_ca_dirs) {
                this->dir_storage.push_back(io::path_utf8(this->root / entry.substr(1)));
            }
            for (const auto& entry : this->dir_storage) {
                this->dirs.emplace_back(entry);
            }
        }
    };

    const auto touch_file = [](const std::filesystem::path& path) {
        std::filesystem::create_directories(path.parent_path());
        const std::array<std::byte, 4> pem {
            std::byte { 'C' },
            std::byte { 'E' },
            std::byte { 'R' },
            std::byte { 'T' },
        };
        io::write_bytes(path, pem);
    };
    const auto no_env = [](const char*) -> const char* { return nullptr; };

    {
        const ScopedCandidates empty_distro(directory / "ca-empty");
        const auto config = io::probe_linux_ca_config(no_env, empty_distro.files, empty_distro.dirs);
        require(config.ca_info.empty() && config.ca_path.empty(), "Missing CA paths must produce empty config");
    }

    {
        const ScopedCandidates ubuntu(directory / "ca-ubuntu");
        const auto ubuntu_bundle = ubuntu.root / "etc/ssl/certs/ca-certificates.crt";
        const auto centos_bundle = ubuntu.root / "etc/pki/tls/certs/ca-bundle.crt";
        touch_file(ubuntu_bundle);
        touch_file(centos_bundle);
        const auto config = io::probe_linux_ca_config(no_env, ubuntu.files, ubuntu.dirs);
        require(config.ca_info == io::path_utf8(ubuntu_bundle), "Ubuntu CA bundle fallback mismatch");
        require(config.ca_path == io::path_utf8(ubuntu.root / "etc/ssl/certs"), "Ubuntu CA dir fallback mismatch");
    }

    {
        const ScopedCandidates centos(directory / "ca-centos");
        const auto centos_bundle = centos.root / "etc/pki/tls/certs/ca-bundle.crt";
        touch_file(centos_bundle);
        const auto config = io::probe_linux_ca_config(no_env, centos.files, centos.dirs);
        require(config.ca_info == io::path_utf8(centos_bundle), "CentOS CA bundle fallback mismatch");
        require(config.ca_path == io::path_utf8(centos.root / "etc/pki/tls/certs"), "CentOS CA dir fallback mismatch");
    }

    {
        const ScopedCandidates hash_only(directory / "ca-hash-only");
        std::filesystem::create_directories(hash_only.root / "etc/ssl/certs");
        std::filesystem::create_directories(hash_only.root / "etc/ssl/certs/ca-certificates.crt");
        const auto config = io::probe_linux_ca_config(no_env, hash_only.files, hash_only.dirs);
        require(config.ca_info.empty(), "Hash-dir-only layout must leave ca_info empty");
        require(
            config.ca_path == io::path_utf8(hash_only.root / "etc/ssl/certs"),
            "Hash-dir-only layout lost ca_path"
        );
    }

    {
        const ScopedCandidates env_distro(directory / "ca-env-priority");
        const auto distro_bundle = env_distro.root / "etc/pki/tls/certs/ca-bundle.crt";
        const auto curl_bundle = directory / "ca-custom/curl-bundle.pem";
        const auto ssl_file = directory / "ca-custom/ssl-cert-file.pem";
        const auto missing_file = io::path_utf8(directory / "ca-custom/missing-bundle.pem");
        touch_file(distro_bundle);
        touch_file(curl_bundle);
        touch_file(ssl_file);

        std::unordered_map<std::string, std::string> env {
            { "CURL_CA_BUNDLE", io::path_utf8(curl_bundle) },
            { "SSL_CERT_FILE", io::path_utf8(ssl_file) },
        };
        const auto lookup = [&](const char* name) -> const char* {
            const auto it = env.find(name);
            return it == env.end() ? nullptr : it->second.c_str();
        };

        require(
            io::probe_linux_ca_config(lookup, env_distro.files, env_distro.dirs).ca_info == io::path_utf8(curl_bundle),
            "CURL_CA_BUNDLE must take priority over SSL_CERT_FILE and distro files"
        );

        env["CURL_CA_BUNDLE"] = missing_file;
        require(
            io::probe_linux_ca_config(lookup, env_distro.files, env_distro.dirs).ca_info == io::path_utf8(ssl_file),
            "Missing CURL_CA_BUNDLE must fall back to SSL_CERT_FILE"
        );

        env.erase("CURL_CA_BUNDLE");
        require(
            io::probe_linux_ca_config(lookup, env_distro.files, env_distro.dirs).ca_info == io::path_utf8(ssl_file),
            "SSL_CERT_FILE must take priority over distro files"
        );

        env["CURL_CA_BUNDLE"] = missing_file;
        env["SSL_CERT_FILE"] = missing_file;
        require(
            io::probe_linux_ca_config(lookup, env_distro.files, env_distro.dirs).ca_info ==
                io::path_utf8(distro_bundle),
            "Missing CURL_CA_BUNDLE and SSL_CERT_FILE must fall back to distro files"
        );
    }

    {
        const ScopedCandidates dir_env_root(directory / "ca-dir-env");
        const auto custom_dir_a = directory / "ca-custom-dirs/dir-a";
        const auto custom_dir_b = directory / "ca-custom-dirs/dir-b";
        const auto missing_dir_a = io::path_utf8(directory / "ca-custom-dirs/missing-a");
        const auto missing_dir_b = io::path_utf8(directory / "ca-custom-dirs/missing-b");
        const auto regular_file = directory / "ca-custom-dirs/not-a-dir.pem";
        std::filesystem::create_directories(custom_dir_a);
        std::filesystem::create_directories(custom_dir_b);
        touch_file(regular_file);

        std::string ssl_cert_dir = io::path_utf8(custom_dir_a);
        const auto lookup = [&](const char* name) -> const char* {
            return std::string_view(name) == "SSL_CERT_DIR" ? ssl_cert_dir.c_str() : nullptr;
        };

        require(
            io::probe_linux_ca_config(lookup, dir_env_root.files, dir_env_root.dirs).ca_path == ssl_cert_dir,
            "Single SSL_CERT_DIR directory was not selected"
        );

        ssl_cert_dir = ":" + missing_dir_a + ":" + io::path_utf8(custom_dir_b) + ":";
        require(
            io::probe_linux_ca_config(lookup, dir_env_root.files, dir_env_root.dirs).ca_path == ssl_cert_dir,
            "Colon-separated SSL_CERT_DIR with an existing segment was rejected"
        );

        ssl_cert_dir = missing_dir_a + ":" + missing_dir_b + ":" + io::path_utf8(regular_file);
        require(
            io::probe_linux_ca_config(lookup, dir_env_root.files, dir_env_root.dirs).ca_path.empty(),
            "Missing SSL_CERT_DIR without distro fallback must produce empty ca_path"
        );

        std::filesystem::create_directories(dir_env_root.root / "etc/pki/tls/certs");
        require(
            io::probe_linux_ca_config(lookup, dir_env_root.files, dir_env_root.dirs).ca_path ==
                io::path_utf8(dir_env_root.root / "etc/pki/tls/certs"),
            "Missing SSL_CERT_DIR must fall back to existing distro directory"
        );
    }

    static_cast<void>(io::probe_linux_ca_config());
}
void compressed_windows() {
    io::Bytes expected(4 * 1024 * 1024 + 131);
    for (size_t i = 0; i < expected.size(); ++i) {
        expected[i] = static_cast<std::byte>((i / 31) % 251);
    }
    for (bool gzip : { false, true }) {
        const auto encoded = gzip ? codec::gzip(expected, 1) : codec::zstd_compress(expected, 1);
        const auto check = [&](std::span<const std::byte> bytes, bool bounded) {
            io::StreamReader source(bytes, 17);
            auto decoded = gzip
                               ? io::gzip_reader(source)
                               : io::zstd_reader(source, bounded ? encoded.size() : std::numeric_limits<size_t>::max());
            for (size_t offset = 0; offset < expected.size();) {
                const size_t count = std::min(static_cast<size_t>(131071), expected.size() - offset);
                const auto part = decoded.take(count);
                require(
                    std::equal(part.begin(), part.end(), expected.begin() + offset),
                    "Stream decompression changed bytes"
                );
                offset += count;
            }
            decoded.require_end();
            if (bounded) {
                require(source.read<uint8_t>() == 0x42, "Zstd stream consumed the following attribute");
            }
        };
        check(encoded, false);
        rejects([&] { check(std::span(encoded).first(encoded.size() - 1), false); });
        if (!gzip) {
            auto followed = encoded;
            followed.push_back(std::byte { 0x42 });
            check(followed, true);
        }
    }
    // Concatenated RFC 1952 multi-member gzip streams must decode seamlessly.
    const auto part_a = std::span(expected).first(150000);
    const auto part_b = std::span(expected).subspan(150000, 175000);
    auto multi = codec::gzip(part_a, 1);
    const auto second = codec::gzip(part_b, 1);
    multi.insert(multi.end(), second.begin(), second.end());
    io::Bytes combined_expected(expected.begin(), expected.begin() + 325000);
    require(codec::gunzip(multi) == combined_expected, "codec::gunzip truncated a multi-member gzip stream");
    {
        io::StreamReader multi_source(multi, 29);
        auto multi_decoded = io::gzip_reader(multi_source);
        const auto part = multi_decoded.take(combined_expected.size());
        require(
            std::equal(part.begin(), part.end(), combined_expected.begin()),
            "gzip_reader truncated a multi-member gzip stream"
        );
        multi_decoded.require_end();
    }
    // A highly compressible final frame can exhaust its compressed input while
    // still holding output internally. The reader must drain before testing EOF.
    const auto compressed = codec::zstd_compress(io::Bytes(5 * 1024 * 1024), 1);
    io::StreamReader source(compressed, 7);
    auto decoded = io::zstd_reader(source);
    decoded.skip(5 * 1024 * 1024);
    decoded.require_end();
}
void compressed_writes() {
    io::Bytes expected(17 * 1024 * 1024 + 113);
    uint32_t random = 37;
    for (size_t i = 0; i < expected.size(); ++i) {
        random = random * 1664525 + 1013904223;
        expected[i] = i % 8 < 3 ? static_cast<std::byte>(random >> 24) : static_cast<std::byte>(i / 1024);
    }
    for (size_t size : { static_cast<size_t>(0), static_cast<size_t>(131075), static_cast<size_t>(2 * 1024 * 1024 - 1),
             expected.size() }) {
        for (int32_t level : { 1, 6 }) {
            for (bool gzip : { false, true }) {
                const auto input = std::span(expected).first(size);
                io::Bytes output;
                const auto read = [&](size_t offset, std::span<std::byte> target) {
                    require(offset <= size && target.size() <= size - offset, "Compression read outside input");
                    std::copy_n(input.begin() + offset, target.size(), target.begin());
                };
                const auto write = [&](std::span<const std::byte> bytes) {
                    output.insert(output.end(), bytes.begin(), bytes.end());
                };
                if (gzip) {
                    codec::gzip_stream(size, read, write, level);
                    require(output == codec::gzip(input, level), "Streamed gzip changed DEFLATE blocks or CRC");
                    require(
                        codec::gunzip(output) == io::Bytes(input.begin(), input.end()), "Streamed gzip payload differs"
                    );
                } else {
                    codec::zstd_stream(size, read, write, level);
                    require(
                        codec::zstd_decompress(output) == io::Bytes(input.begin(), input.end()),
                        "Streamed Zstd payload differs"
                    );
                }
            }
        }
    }
}
void spz_shapes(const std::filesystem::path& directory) {
    for (uint32_t degree = 0; degree <= splat::MAX_SH_DEGREE; ++degree) {
        splat::Splat source(97, degree);
        {
            auto chunk = source.pin_write_chunk(0, splat::ColAll, true);
            const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
            const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
            const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
            const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
            const auto rot = Eigen::Quaternionf(0.2f, -0.8f, 0.4f, -0.1f).normalized();
            for (size_t i = 0; i < chunk.count(); ++i) {
                x[i] = static_cast<float>(i) / 13;
                y[i] = -static_cast<float>(i) / 17;
                z[i] = static_cast<float>(i) / 19;
                sx[i] = 0.3f;
                sy[i] = 0.7f;
                sz[i] = 1.1f;
                qx[i] = rot.x();
                qy[i] = rot.y();
                qz[i] = rot.z();
                qw[i] = rot.w();
                alpha[i] = static_cast<float>(i) / 96;
                r[i] = static_cast<float>(static_cast<int32_t>((i + 0) % 23) - 11) / 16;
                g[i] = static_cast<float>(static_cast<int32_t>((i + 1) % 23) - 11) / 16;
                b[i] = static_cast<float>(static_cast<int32_t>((i + 2) % 23) - 11) / 16;
                if (degree > 0) {
                    const auto sh = chunk.sh_row(i);
                    for (size_t c = 0; c < sh.size(); ++c) {
                        sh[c] = static_cast<float>(static_cast<int32_t>((i + 3 + c) % 23) - 11) / 16;
                    }
                }
            }
        }
        for (size_t count : { static_cast<size_t>(0), static_cast<size_t>(1), source.size() }) {
            const splat::Splat empty_source(0, degree);
            const auto& input = count == 0 ? empty_source : source;
            std::vector<uint32_t> indices(count);
            for (size_t i = 0; i < count; ++i) {
                indices[i] = static_cast<uint32_t>((source.size() - 1 - i) / 2);
            }
            const auto expected_path = directory / "expected.uspz";
            io::SpzFile(3, 6, io::FileOptions::default_sh_bits, false).write(expected_path, input, indices);
            const auto expected = io::SpzFile().read(expected_path, degree);
            require(expected.size() == count, "SPZ output count changed");
            for (int32_t version : { 3, 4 }) {
                const io::SpzFile format(version, 6);
                const auto path = directory / "shape.spz";
                format.write(path, input, indices);
                same(expected, io::read_splat(path, 3));
                same(format.read(path, degree), io::read_splat(path, degree));
                require(io::read_splat(path).sh_degree == std::min(degree, format.max_sh_degree()), "SPZ file header did not use its version's SH limit");
            }
        }
        // Compression level -1 on .spz uses default gzip compression (not raw uncompressed .uspz).
        const auto default_level_path = directory / "default_level.spz";
        io::SpzFile(3, -1).write(default_level_path, source, {});
        const auto compressed_bytes = io::read_bytes(default_level_path);
        require(
            compressed_bytes.size() >= 2 && compressed_bytes[0] == std::byte { 0x1f } &&
                compressed_bytes[1] == std::byte { 0x8b },
            "SPZ v3 with compression level -1 wrote uncompressed bytes"
        );
        require(io::read_splat(default_level_path, degree).size() == source.size(), "Empty indices identity SPZ write failed");
    }
    // PlyFile::write must clamp alpha >= 1.0 (e.g. opaque or SOG v3 > 1.0) without emitting +inf/NaN.
    {
        splat::Splat edge(4, 0);
        constexpr std::array<float, 4> alphas { 0.0f, 0.5f, 1.0f, 1.5625f };
        for (size_t i = 0; i < edge.size(); ++i) {
            edge.set_scale(i, Eigen::Vector3f::Ones());
            edge.set_opacity(i, alphas[i]);
        }
        const auto ply_path = directory / "opacity_edges.ply";
        io::PlyFile().write(ply_path, edge, {});
        const auto decoded = io::PlyFile().read(ply_path);
        require(decoded.size() == edge.size(), "PLY identity write count mismatch");
        for (size_t i = 0; i < decoded.size(); ++i) {
            require(std::isfinite(decoded.opacity(i)), "PLY emitted non-finite opacity for edge alpha");
        }
        require(decoded.opacity(0) == 0.0f && decoded.opacity(2) == 1.0f && decoded.opacity(3) == 1.0f, "PLY opacity endpoint round-trip failed");
    }
}
void format_streams(const std::filesystem::path& directory) {
    splat::Splat source(300001, 3);
    for (size_t page = 0; page < source.page_count(); ++page) {
        auto chunk = source.pin_write_chunk(page, splat::ColAll, true);
        const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
        const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
        for (size_t local = 0; local < chunk.count(); ++local) {
            const size_t i = chunk.start_row() + local;
            x[local] = static_cast<float>(i % 97) / 8;
            y[local] = static_cast<float>(i % 113) / 8;
            z[local] = static_cast<float>(i % 127) / 8;
            sx[local] = 0.5f;
            sy[local] = 0.25f;
            sz[local] = 1.0f;
            qx[local] = 0.0f;
            qy[local] = 0.0f;
            qz[local] = 0.0f;
            qw[local] = 1.0f;
            alpha[local] = static_cast<float>(i % 255) / 255;
            r[local] = static_cast<float>(static_cast<int32_t>((i * 7 + 0) % 97) - 48) / 128;
            g[local] = static_cast<float>(static_cast<int32_t>((i * 7 + 3) % 97) - 48) / 128;
            b[local] = static_cast<float>(static_cast<int32_t>((i * 7 + 6) % 97) - 48) / 128;
            const auto sh = chunk.sh_row(local);
            for (size_t c = 0; c < sh.size(); ++c) {
                sh[c] = static_cast<float>(static_cast<int32_t>((i * 7 + (c + 3) * 3) % 97) - 48) / 128;
            }
        }
    }
    std::vector<uint32_t> indices(source.size());
    std::iota(indices.begin(), indices.end(), 0);
    const auto check = [&](const io::IFile& format, const char* name) {
        const auto path = directory / name;
        const auto repeat_path = directory / (std::string("repeat_") + name);
        format.write(path, source, indices);
        format.write(repeat_path, source, indices);
        const auto bytes = io::read_bytes(path);
        require(io::read_bytes(repeat_path) == bytes, (std::string("Repeated streaming writers differ: ") + name).c_str());
        for (uint32_t retained : { 0u, 3u }) {
            const auto direct = format.read(path, retained);
            const auto file = io::read_splat(path, retained);
            same(direct, file);
            require(
                file.block_offsets == std::vector<size_t> { 0 } &&
                    file.block_counts == std::vector<size_t> { source.size() },
                "Streaming path lost block metadata"
            );
        }
        if (std::string(name) != "scene.splat") {
            io::write_bytes(path, std::span(bytes).first(bytes.size() - 1));
            rejects([&] { io::read_splat(path); });
        }
    };
    check(io::PlyFile(), "scene.PLY");
    check(io::SplatFile(), "scene.splat");
    check(io::SpzFile(3, 1), "v3.spz");
    check(io::SpzFile(4, 1), "v4.spz");
    check(io::EszFile(true), "high.esz");
    check(io::EszFile(false), "low.esz");
}
} // namespace
int main() {
    const auto directory =
        std::filesystem::temp_directory_path() /
        ("splat-streaming-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(this->path, error);
        }
    } cleanup { directory };
    try {
        file_backends(directory);
        linux_ca_probing(directory);
        compressed_windows();
        compressed_writes();
        spz_shapes(directory);
        format_streams(directory);
        std::cout << "Native file stream, bounded compression, and streaming format parity passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
