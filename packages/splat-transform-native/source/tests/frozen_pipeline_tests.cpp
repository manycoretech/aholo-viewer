import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.splat;
import splat_transform.io;
import splat_transform.pipeline;

using namespace splat_transform;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
void save_json(const std::filesystem::path& path, const io::Json& value) {
    const auto text = value.dump();
    io::write_bytes(path, std::as_bytes(std::span(text)));
}
void prepare(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory / "inputs");
    std::filesystem::create_directories(directory / "outputs");
    for (const bool second : { false, true }) {
        splat::Splat data(second ? 7 : 12, 3);
        for (size_t i = 0; i < data.size(); ++i) {
            auto point = data.get(i);
            point.mean = { static_cast<float>(i) * 0.125f + (second ? 100 : 0), static_cast<float>(i % 3) * 0.125f,
                static_cast<float>(i % 5) * 0.0625f };
            point.scale = { 0.125f, 0.25f, 0.0625f };
            point.rotation = Eigen::Quaternionf::Identity();
            point.opacity = 0.75f;
            for (size_t c = 0; c < point.sh.size(); ++c) {
                point.sh[c] =
                    c < 3 ? static_cast<float>((i + c) % 4 + 1) * 0.125f : static_cast<float>(std::sin(i + c) * 0.05);
            }
            data.set(i, point);
        }
        io::write_splat(
            directory / "inputs" / (second ? "second.ply" : "first.ply"), data, { .enable_morton_sort = false }
        );
        save_json(
            directory / "inputs" / (second ? "second.json" : "first.json"),
            { { "transform", { 1, 0, 0, second ? -10 : 10, 0, 1, 0, 20, 0, 0, 1, 30, 0, 0, 0, 1 } },
                { "deletedIndices", { second ? 4 : 2 } } }
        );
    }
    io::Bytes scores;
    for (size_t i = 0; i < 19; ++i) {
        io::append(scores, static_cast<float>(i));
    }
    io::write_bytes(directory / "inputs/scores.bin", scores);
}
void equal_data(const splat::Splat& first, const splat::Splat& second) {
    require(
        first.size() == second.size() && first.sh_degree == second.sh_degree, "Frozen pipeline changed output schema"
    );
    for (size_t page = 0; page < first.page_count(); ++page) {
        const auto a = first.pin_read_chunk(page);
        const auto b = second.pin_read_chunk(page);
        for (size_t row = 0; row < a.count(); ++row) {
            for (size_t c = 0; c < first.attribute_count(); ++c) {
                require(
                    a.attribute(row, c) == b.attribute(row, c),
                    "Frozen pipeline changed an attribute or alias"
                );
            }
        }
    }
}
void verify(const std::filesystem::path& fixtures) {
    for (const auto name : { "read-modify", "formats", "auto-lod", "auto-chunk-defaults", "auto-chunk-business",
             "flex-lod", "skeleton-lod", "split-splat" }) {
        const auto file = fixtures / (std::string(name) + ".json");
        pipeline::run(io::read_json(file), file);
    }
    const auto source = io::read_splat("outputs/modify-source.ply");
    require(source.size() == 17 && source.sh_degree == 3, "Legacy Modify changed its deletion or SH behavior");
    equal_data(source, io::read_splat("outputs/modify-alias.ply"));
    equal_data(source, io::read_splat("outputs/modify-result.ply"));
    size_t row = 0;
    for (size_t i = 0; i < 19; ++i) {
        if (i == 1 || i == 14) {
            continue;
        }
        const float expected_x =
            i < 12 ? static_cast<float>(i) * 0.125f + 10 : static_cast<float>(i - 12) * 0.125f + 90;
        require(source.mean(row++).x() == expected_x, "Read order or block-relative patch behavior changed");
    }
    equal_data(io::read_splat("outputs/high.esz"), io::read_splat("outputs/repeated-high.esz"));
    equal_data(io::read_splat("outputs/auto-default.ply"), io::read_splat("outputs/auto-explicit.ply"));
    const auto indices = io::read_bytes("outputs/original-indices.bin");
    require(indices.size() == 6 * sizeof(uint32_t), "FlexLod default target rounding changed");
    io::ByteReader reader(indices);
    for (uint32_t i = 13; i < 19; ++i) {
        require(reader.read<uint32_t>() == i, "FlexLod original index order changed");
    }
    const auto meta = io::read_json("outputs/default-low/lod-meta.json");
    require(
        meta == io::read_json("outputs/default-high/lod-meta.json") &&
            meta == io::read_json("outputs/default-high-repeat/lod-meta.json"),
        "Repeated Write changed default LOD metadata"
    );
    for (const auto& name : meta.at("files")) {
        equal_data(
            io::read_splat(std::filesystem::path("outputs/default-high") / name.get<std::string>()),
            io::read_splat(std::filesystem::path("outputs/default-high-repeat") / name.get<std::string>())
        );
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--prepare") {
            prepare(io::utf8_path(argv[2]));
            return 0;
        }
        require(argc == 2, "Expected the frozen pipeline fixture directory");
        const auto fixtures = std::filesystem::absolute(io::utf8_path(argv[1]));
        const auto directory =
            std::filesystem::temp_directory_path() /
            ("splat-frozen-pipelines-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(directory);
        struct Cleanup {
            std::filesystem::path directory;
            std::filesystem::path previous;
            ~Cleanup() {
                std::error_code error;
                std::filesystem::current_path(this->previous, error);
                std::filesystem::remove_all(this->directory, error);
            }
        } cleanup { directory, std::filesystem::current_path() };
        prepare(directory);
        std::filesystem::current_path(directory);
        verify(fixtures);
        std::cout << "Eight frozen version 1 pipelines execute unchanged with relative cwd paths\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
