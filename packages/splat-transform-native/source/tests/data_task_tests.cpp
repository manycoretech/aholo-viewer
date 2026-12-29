#include <codec/codec.h>
#include <pipeline/runner.h>
#include <pipeline/task.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numeric>
#include <optional>

using namespace splat_transform;
using io::Json;
namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
bool same_paths(const Json& actual, const Json& expected) {
    return actual.is_array() && expected.is_array() &&
           std::is_permutation(actual.begin(), actual.end(), expected.begin(), expected.end());
}
template<typename F>
void rejects(F&& action) {
    bool failed = false;
    try {
        action();
    } catch (const std::exception&) {
        failed = true;
    }
    require(failed, "Invalid task input was accepted");
}
std::shared_ptr<splat::Splat> cloud(size_t count, uint32_t degree, float base = 0) {
    auto result = std::make_shared<splat::Splat>(count, degree);
    for (size_t page = 0; page < result->page_count(); ++page) {
        auto chunk = result->pin_write_chunk(page, splat::ColAll, true);
        const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
        const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
        const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
        const auto r = chunk.red(), g = chunk.green(), b = chunk.blue();
        for (size_t local = 0; local < chunk.count(); ++local) {
            const size_t i = chunk.start_row() + local;
            x[local] = base + static_cast<float>(i % 16) * 0.02f;
            y[local] = static_cast<float>(i / 16) * 0.02f;
            z[local] = static_cast<float>(i % 7) * 0.01f;
            sx[local] = 0.125f;
            sy[local] = 0.25f;
            sz[local] = 0.0625f;
            qx[local] = 0.0f;
            qy[local] = 0.0f;
            qz[local] = 0.0f;
            qw[local] = 1.0f;
            alpha[local] = 0.75f;
            const float dc = 0.25f + static_cast<float>(i % 4) * 0.125f;
            r[local] = dc;
            g[local] = dc;
            b[local] = dc;
            if (degree > 0) {
                const auto sh = chunk.sh_row(local);
                for (size_t c = 0; c < sh.size(); ++c) {
                    sh[c] = static_cast<float>(std::sin(i + c + 3) * 0.05);
                }
            }
        }
    }
    result->block_offsets = { 0 };
    result->block_counts = { count };
    result->compute_bounding_box();
    return result;
}
void equal_point(const splat::Gaussian& actual, const splat::Gaussian& expected) {
    require(actual.sh.size() == expected.sh.size(), "SH storage size changed");
    for (size_t c = 0; c < splat::ShOffset + actual.sh.size() - 3; ++c) {
        require(actual.attribute(c) == expected.attribute(c), "A complete Gaussian attribute changed");
    }
}
void equal_data(const splat::Splat& actual, const splat::Splat& expected) {
    require(
        actual.size() == expected.size() && actual.sh_degree == expected.sh_degree, "Splat size or SH degree changed"
    );
    for (size_t page = 0; page < actual.page_count(); ++page) {
        const auto a = actual.pin_read_chunk(page);
        const auto b = expected.pin_read_chunk(page);
        for (size_t i = 0; i < a.count(); ++i) {
            for (size_t c = 0; c < actual.attribute_count(); ++c) {
                require(a.attribute(i, c) == b.attribute(i, c), "A complete Gaussian attribute changed");
            }
        }
    }
}
void single_block(const splat::Splat& data) {
    require(
        data.block_offsets == std::vector<size_t> { 0 } && data.block_counts == std::vector<size_t> { data.size() },
        "Output is not a single block"
    );
    if (!data.size()) {
        require(data.bounding_box.isEmpty(), "Empty result has nonempty bounds");
    }
    for (size_t page = 0; page < data.page_count(); ++page) {
        const auto chunk = data.pin_read_chunk(page, splat::ColGeometry);
        for (size_t i = 0; i < chunk.count(); ++i) {
            require(data.bounding_box.contains(chunk.get(i).bounding_box()), "Bounds omit a rotated Gaussian");
        }
    }
}
void save_json(const std::filesystem::path& path, const Json& value) {
    const auto text = value.dump();
    io::write_bytes(path, std::as_bytes(std::span(text)));
}
void put_resource(pipeline::TaskContext& context, const char* name, pipeline::Resource resource) {
    context.set({ { "output", name } }, std::move(resource));
}
const pipeline::SplatPtr& get(const pipeline::TaskContext& context, const char* name) {
    return context.splat_ptr({ { "input", name } });
}
void task(
    std::string_view name, const Json& config, pipeline::TaskContext& context, const Json& release = Json::array()
) {
    context.begin_task(release);
    pipeline::create_task(name)->exec(config, context);
    context.finish_task();
}

void modify_contracts(const std::filesystem::path& directory) {
    const auto patch = directory / "modify.json";
    const Json transform = Json::array({ 1, 0, 0, 10, 0, 1, 0, 20, 0, 0, 1, 30, 0, 0, 0, 1 });
    save_json(
        patch, { { "transform", transform }, { "deletedIndices", { 2 } },
                   { "indicesTransform",
                       Json::array(
                           { { { "indices", { 2 } },
                               { "transform", Json::array({ 0, -2, 0, 0, 2, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1 }) } } }
                       ) } }
    );
    struct Extension {
        Json config;
        std::array<std::optional<float>, 4> rgba;
    };
    const std::vector<Extension> extensions {
        { Json::object(), {} },
        { Json { { "rgba", { 0.5, 0.25, 2.0, 1.25 } } }, { 0.5f, 0.25f, 2.0f, 1.25f } },
        { Json { { "rgba", Json::object({ { "r", 0.5 }, { "a", 1.25 } }) } },
            { 0.5f, std::nullopt, std::nullopt, 1.25f } },
        { Json { { "rgba", Json::object() } }, {} },
        { Json { { "rgba", Json::object({ { "x", 1 } }) } }, {} },
        { Json { { "rgba", { 0, 1, 2 } } }, {} },
        { Json { { "rgba", Json::array() } }, {} },
        { Json { { "rgba", nullptr } }, {} },
        { Json { { "rgba", 1 } }, {} },
        { Json { { "rgba", "rgba" } }, {} },
        { Json { { "maxShDegree", 0 } }, {} },
        { Json { { "maxShDegree", 9 } }, {} },
        { Json { { "rgba", { 0, 0, 0, 1 } }, { "maxShDegree", 1 } }, { 0.0f, 0.0f, 0.0f, 1.0f } },
    };
    for (uint32_t degree = 0; degree <= splat::MAX_SH_DEGREE; ++degree) {
        for (const auto& extension : extensions) {
            auto source = cloud(4, degree);
            pipeline::TaskContext context;
            put_resource(context, "source", source);
            put_resource(context, "alias", source);
            auto expected = *source;
            const Json original { { "input", "source" }, { "output", "result" }, { "modifyPaths", { patch } } };
            pipeline::modify(expected, original);
            for (size_t i = 0; i < expected.size(); ++i) {
                for (size_t c = 0; c < extension.rgba.size(); ++c) {
                    if (extension.rgba[c]) {
                        expected.set_attribute(i, splat::Red + c, *extension.rgba[c]);
                    }
                }
            }
            if (extension.config.contains("maxShDegree")) {
                expected.limit_sh_degree(extension.config.at("maxShDegree").get<uint32_t>());
            }
            auto config = original;
            config.update(extension.config);
            task("Modify", config, context);
            require(
                get(context, "source") == source && get(context, "alias") == source && get(context, "result") == source,
                "Modify lost in-place alias semantics"
            );
            equal_data(*source, expected);
            require(
                source->size() == 3 && source->block_offsets == std::vector<size_t> { 0 } &&
                    source->block_counts == std::vector<size_t> { 3 },
                "Modify did not update single-block metadata after deletion"
            );
        }
        auto source = cloud(4, degree);
        pipeline::TaskContext context;
        put_resource(context, "source", source);
        task("Modify", { { "input", "source" }, { "output", "source" }, { "maxShDegree", 4 } }, context);
        require(source->sh_degree == degree, "Modify generated new SH bands");
        const auto unchanged = *source;
        for (const Json& invalid :
            { Json { { "rgba", { 0, 0, "bad", 1 } } },
                Json { { "rgba", { 0, 0, true, 1 } } }, Json { { "rgba", Json::object({ { "r", "bad" } }) } },
                Json { { "rgba", Json::object({ { "a", nullptr } }) } },
                Json { { "maxShDegree", nullptr } }, Json { { "rgba", { 0, 0, 0, 1 } }, { "maxShDegree", "bad" } } }) {
            Json config { { "input", "source" }, { "output", "bad" }, { "modifyPaths", { patch } } };
            config.update(invalid);
            rejects([&] { task("Modify", config, context); });
            equal_data(*source, unchanged);
            rejects([&] { context.input({ { "input", "bad" } }); });
        }
        // Only finite nonnegative channels are applied; omitted, negative, and non-finite channels stay unchanged.
        {
            auto filtered = cloud(4, degree);
            auto expected = cloud(4, degree);
            pipeline::TaskContext filtered_context;
            put_resource(filtered_context, "source", filtered);
            task(
                "Modify",
                { { "input", "source" }, { "output", "source" },
                    { "rgba", Json::array(
                                  { -0.5, 0.25, std::numeric_limits<double>::infinity(),
                                      std::numeric_limits<double>::quiet_NaN() }
                              ) } },
                filtered_context
            );
            for (size_t i = 0; i < expected->size(); ++i) {
                expected->set_attribute(i, splat::Green, 0.25f);
            }
            equal_data(*filtered, *expected);
        }
        {
            auto filtered = cloud(4, degree);
            auto expected = cloud(4, degree);
            pipeline::TaskContext filtered_context;
            put_resource(filtered_context, "source", filtered);
            task(
                "Modify",
                { { "input", "source" }, { "output", "source" },
                    { "rgba", Json::object({ { "r", -0.5 }, { "a", 1.25 } }) } },
                filtered_context
            );
            for (size_t i = 0; i < expected->size(); ++i) {
                expected->set_attribute(i, splat::Alpha, 1.25f);
            }
            equal_data(*filtered, *expected);
        }
    }
}

void modify_block_contracts(const std::filesystem::path& directory) {
    std::vector<splat::Splat> parts;
    for (const auto [count, base] :
        { std::pair<size_t, float> { 3, 0.0f }, { 2, 10.0f }, { 3, 20.0f }, { 2, 30.0f } }) {
        parts.push_back(*cloud(count, 1, base));
    }
    auto source = std::make_shared<splat::Splat>(splat::combine(std::move(parts)));
    const auto original = *source;
    pipeline::TaskContext context;
    put_resource(context, "source", source);
    put_resource(context, "alias", source);

    const auto delete_first = directory / "delete-first.json";
    const auto delete_second = directory / "delete-second.json";
    const auto delete_all = directory / "delete-all.json";
    save_json(delete_first, { { "deletedIndices", { 1 } } });
    save_json(delete_second, { { "deletedIndices", { 2 } } });
    save_json(delete_all, { { "deletedIndices", { 255 } } });
    const auto apply = [&](const Json& paths) {
        task("Modify", { { "input", "source" }, { "output", "result" }, { "modifyPaths", paths } }, context);
        require(
            get(context, "source") == source && get(context, "alias") == source && get(context, "result") == source,
            "Repeated Modify lost in-place alias semantics"
        );
    };

    // Delete from multiple blocks, including an entire middle block; leave the last block unpatched.
    apply(Json::array({ delete_second, delete_all, delete_first }));
    require(
        source->block_offsets == std::vector<size_t> { 0, 2, 2, 4 } &&
            source->block_counts == std::vector<size_t> { 2, 0, 2, 2 },
        "Modify did not rebuild block ranges after deletion"
    );
    equal_data(*source, original.select(std::array<uint32_t, 6> { 0, 2, 6, 7, 8, 9 }));

    const Json translation = Json::array({ 1, 0, 0, 100, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 });
    const auto empty_block = directory / "empty-block-transform.json";
    const auto group_transform = directory / "group-transform.json";
    save_json(empty_block, { { "transform", translation } });
    save_json(
        group_transform,
        { { "indicesTransform", Json::array({ { { "indices", { 1 } }, { "transform", translation } } }) } }
    );

    // Patch local index 1 in the shifted third block and delete from the shifted last block.
    apply(Json::array({ "", empty_block, group_transform, delete_first }));
    require(
        source->block_offsets == std::vector<size_t> { 0, 2, 2, 4 } &&
            source->block_counts == std::vector<size_t> { 2, 0, 2, 1 },
        "Repeated Modify did not retain empty blocks and update counts"
    );
    auto expected = original.select(std::array<uint32_t, 5> { 0, 2, 6, 7, 9 });
    expected.set_attribute(3, splat::X, expected.attribute(3, splat::X) + 100);
    equal_data(*source, expected);

    // Local indices in a previously modified block refer to its current, compacted contents.
    apply(Json::array({ delete_second }));
    require(
        source->block_offsets == std::vector<size_t> { 0, 1, 1, 3 } &&
            source->block_counts == std::vector<size_t> { 1, 0, 2, 1 },
        "Repeated deletion did not shift unpatched blocks"
    );
    expected = original.select(std::array<uint32_t, 4> { 0, 6, 7, 9 });
    expected.set_attribute(2, splat::X, expected.attribute(2, splat::X) + 100);
    equal_data(*source, expected);

    const auto clear = Json::array({ delete_all, delete_all, delete_all, delete_all });
    apply(clear);
    require(
        source->size() == 0 && source->block_offsets == std::vector<size_t> { 0, 0, 0, 0 } &&
            source->block_counts == std::vector<size_t> { 0, 0, 0, 0 },
        "Deleting all Gaussians did not retain empty block slots"
    );
    apply(clear);
    require(
        source->size() == 0 && source->block_offsets == std::vector<size_t> { 0, 0, 0, 0 } &&
            source->block_counts == std::vector<size_t> { 0, 0, 0, 0 },
        "Modifying empty blocks changed their layout"
    );
}

void select_contracts(const std::filesystem::path& directory) {
    const std::array<uint32_t, 4> input { 8, 2, 8, 5 };
    io::Bytes bytes;
    for (auto index : input) {
        io::append(bytes, index);
    }
    save_json(directory / "indices.json", input);
    save_json(directory / "object.json", { { "indices", input } });
    io::write_bytes(directory / "indices.bin", bytes);
    io::write_bytes(directory / "indices.zst", codec::zstd_compress(bytes));
    io::write_bytes(directory / "bad.bin", std::span(bytes).first(7));
    io::write_bytes(directory / "bad.zst", codec::zstd_compress(std::span(bytes).first(7)));
    for (uint32_t degree = 0; degree <= splat::MAX_SH_DEGREE; ++degree) {
        auto source = cloud(10, degree);
        const auto unchanged = *source;
        pipeline::TaskContext context;
        put_resource(context, "source", source);
        put_resource(context, "alias", source);
        for (const auto name : { "", "indices.json", "object.json", "indices.bin", "indices.zst" }) {
            Json config { { "input", "source" }, { "output", "result" } };
            if (std::string_view(name).empty()) {
                config["indices"] = input;
            } else {
                config["indicesPath"] = directory / name;
            }
            task("Select", config, context);
            const auto& actual = *get(context, "result");
            require(actual.size() == input.size() && actual.sh_degree == degree, "Selection size or SH degree changed");
            single_block(actual);
            require(
                actual.partition_identity(0) != source->partition_identity(0) &&
                    (degree == 0 || actual.partition_identity(3) != source->partition_identity(3)),
                "Selection aliases SH storage"
            );
            for (size_t i = 0; i < input.size(); ++i) {
                equal_point(actual.get(i), source->get(input[i]));
            }
        }
        for (const Json& invalid : { Json::object(), Json { { "indices", input }, { "indicesPath", "missing" } },
                 Json { { "indices", { "bad" } } }, Json { { "indices", { 10 } } },
                 Json { { "indices", nullptr } }, Json { { "indicesPath", directory / "bad.bin" } },
                 Json { { "indicesPath", directory / "bad.zst" } } }) {
            Json config { { "input", "source" }, { "output", "source" } };
            config.update(invalid);
            rejects([&] { task("Select", config, context); });
            require(get(context, "source") == source, "Invalid selection replaced a resource");
            equal_data(*source, unchanged);
        }
        task("Select", { { "input", "source" }, { "output", "source" }, { "indices", Json::array() } }, context);
        require(
            get(context, "source")->size() == 0 && get(context, "source")->sh_degree == degree,
            "Empty selection changed its schema"
        );
        single_block(*get(context, "source"));
        equal_data(*get(context, "alias"), unchanged);
    }
}
void replace_contracts() {
    for (uint32_t degree = 0; degree <= splat::MAX_SH_DEGREE; ++degree) {
        for (bool same_object : { false, true }) {
            for (const auto output : { "result", "source", "patch", "alias" }) {
                auto source = cloud(5, degree), patch = same_object ? source : cloud(4, degree, 100);
                const auto original_source = *source, original_patch = *patch;
                pipeline::TaskContext context;
                put_resource(context, "source", source);
                put_resource(context, "alias", source);
                put_resource(context, "patch", patch);
                put_resource(context, "result", cloud(1, 0));
                task(
                    "ReplaceAppend",
                    { { "input", "source" }, { "patch", same_object ? "alias" : "patch" }, { "output", output },
                        { "sourceIndices", { 3, 1, 3 } } },
                    context
                );
                const auto& actual = *get(context, output);
                require(
                    actual.size() == 5 + patch->size() - 3 && actual.sh_degree == degree,
                    "ReplaceAppend count or SH degree changed"
                );
                single_block(actual);
                for (size_t i = 0; i < source->size(); ++i) {
                    equal_point(
                        actual.get(i), i == 3   ? patch->get(2)
                                       : i == 1 ? patch->get(1)
                                                : source->get(i)
                    );
                }
                for (size_t i = 3; i < patch->size(); ++i) {
                    equal_point(actual.get(5 + i - 3), patch->get(i));
                }
                equal_data(*source, original_source);
                equal_data(*patch, original_patch);
                get(context, output)->set_attribute(0, splat::Red, -100);
                equal_data(*source, original_source);
                equal_data(*patch, original_patch);
            }
        }
        auto source = cloud(5, degree), patch = cloud(2, degree, 100);
        pipeline::TaskContext context;
        put_resource(context, "source", source);
        put_resource(context, "patch", patch);
        task(
            "ReplaceAppend",
            { { "input", "source" }, { "patch", "source" }, { "output", "same" }, { "sourceIndices", { 4, 0 } } },
            context
        );
        require(get(context, "same")->size() == 8, "Same-key source/patch count differs");
        equal_point(get(context, "same")->get(4), source->get(0));
        equal_point(get(context, "same")->get(0), source->get(1));
        for (const Json& invalid : { Json { { "sourceIndices", { 0, 1, 2 } } },
                 Json { { "sourceIndices", { "bad" } } }, Json { { "sourceIndices", { 5 } } },
                 Json { { "sourceIndices", nullptr } },
                 Json { { "patch", "missing" }, { "sourceIndices", Json::array() } } }) {
            Json config { { "input", "source" }, { "patch", "patch" }, { "output", "source" } };
            config.update(invalid);
            rejects([&] { task("ReplaceAppend", config, context); });
            require(
                get(context, "source") == source && get(context, "patch") == patch,
                "Invalid ReplaceAppend changed ownership"
            );
        }
        put_resource(context, "wrong-sh", cloud(1, (degree + 1) % 4));
        rejects([&] {
            task(
                "ReplaceAppend",
                { { "input", "source" }, { "patch", "wrong-sh" }, { "output", "source" },
                    { "sourceIndices", Json::array() } },
                context
            );
        });
        put_resource(context, "patch", cloud(0, degree));
        task(
            "ReplaceAppend",
            { { "input", "source" }, { "patch", "patch" }, { "output", "empty-patch" },
                { "sourceIndices", Json::array() } },
            context
        );
        equal_data(*get(context, "empty-patch"), *source);
        task(
            "ReplaceAppend",
            { { "input", "patch" }, { "patch", "source" }, { "output", "appended" },
                { "sourceIndices", Json::array() } },
            context, { "source", "patch" }
        );
        equal_data(*get(context, "appended"), *source);
        single_block(*get(context, "appended"));
        rejects([&] { get(context, "source"); });
        rejects([&] { get(context, "patch"); });
    }
}

std::vector<pipeline::SingleFile> bundle(uint32_t degree, uint32_t metadata_degree) {
    Json tree = Json::array();
    for (const auto ref : { std::array { 0u, 1u, 2u }, std::array { 1u, 3u, 1u }, std::array { 0u, 5u, 2u },
             std::array { 0u, 1u, 2u }, std::array { 0u, 8u, 0u } }) {
        Json lods = Json::array(
            { Json::object(), Json::object(), Json::object(),
                { { "file", ref[0] }, { "offset", ref[1] }, { "count", ref[2] } }, Json::object() }
        );
        tree.push_back({ { "lods", lods } });
    }
    const Json meta { { "levels", 5 }, { "shDegree", metadata_degree }, { "files", { "a.esz", "b.esz" } }, { "tree", tree } };
    return { { "lod-meta.json", meta.dump() }, { "a.esz", cloud(8, degree, 100), true },
        { "b.esz", cloud(6, degree, 500) } };
}
void extract_contracts() {
    for (uint32_t degree = 0; degree <= splat::MAX_SH_DEGREE; ++degree) {
        auto files = bundle(degree, degree == 4 ? 9 : degree);
        auto first = std::get<pipeline::SplatPtr>(files[1].content),
             second = std::get<pipeline::SplatPtr>(files[2].content);
        const auto original_first = *first, original_second = *second;
        pipeline::TaskContext context;
        put_resource(context, "lod", files);
        put_resource(context, "alias", first);
        const Json config { { "input", "lod" }, { "output", "result" }, { "level", 3 } };
        task("ExtractLodLevel", config, context);
        auto result = get(context, "result");
        require(result->size() == 7 && result->sh_degree == degree, "LOD interval count or SH degree changed");
        single_block(*result);
        const std::array<splat::Gaussian, 7> expected { first->get(1), first->get(2), second->get(3), first->get(5),
            first->get(6), first->get(1), first->get(2) };
        require(
            result->partition_identity(0) != first->partition_identity(0) &&
                result->partition_identity(0) != second->partition_identity(0) &&
                (degree == 0 || (result->partition_identity(3) != first->partition_identity(3) &&
                                    result->partition_identity(3) != second->partition_identity(3))),
            "Extracted SH aliases a chunk"
        );
        for (size_t i = 0; i < expected.size(); ++i) {
            equal_point(result->get(i), expected[i]);
        }
        task(
            "Modify", { { "input", "result" }, { "output", "pick" }, { "rgba", { 0, 0, 0, 1 } }, { "maxShDegree", 0 } },
            context
        );
        equal_data(*first, original_first);
        equal_data(*second, original_second);
        for (const Json& level : { Json(-1), Json(5), Json(true), Json(nullptr) }) {
            auto invalid = config;
            invalid["level"] = level;
            rejects([&] { task("ExtractLodLevel", invalid, context); });
        }
        auto missing = config;
        missing.erase("level");
        rejects([&] { task("ExtractLodLevel", missing, context); });
        auto plain = config;
        plain["input"] = "alias";
        rejects([&] { task("ExtractLodLevel", plain, context); });
        put_resource(context, "lod", std::vector<pipeline::SingleFile> { files[1] });
        rejects([&] { task("ExtractLodLevel", config, context); });
        auto empty_meta = Json::parse(std::get<std::string>(files[0].content));
        empty_meta["tree"] = Json::array();
        files[0].content = empty_meta.dump();
        put_resource(context, "lod", files);
        task("ExtractLodLevel", { { "input", "lod" }, { "output", "lod" }, { "level", 3 } }, context);
        require(
            get(context, "lod")->size() == 0 && get(context, "lod")->sh_degree == degree,
            "Empty LOD extraction changed schema"
        );
        single_block(*get(context, "lod"));
    }
}

Json esz_meta(const std::filesystem::path& path) {
    const auto decoded = codec::zstd_decompress(io::read_bytes(path));
    io::ByteReader reader(decoded);
    require(reader.read<uint32_t>() == 0x262834, "Invalid ESZ magic");
    const auto bytes = reader.take(reader.read<uint32_t>());
    return Json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}
void shared_lod_contracts(const std::filesystem::path& directory) {
    pipeline::TaskContext context;
    auto source = cloud(256, 3);
    put_resource(context, "source", source);
    const Json levels = Json::array(
        { { { "precision", 1 }, { "scaleBoost", 1 } }, { { "precision", 0.5 }, { "scaleBoost", 1 } },
            { { "precision", 0.25 }, { "scaleBoost", 1 } }, { { "precision", 0.05 }, { "scaleBoost", 1.01 } },
            { { "precision", 0.01 }, { "scaleBoost", 1.02 } } }
    );
    task(
        "AutoChunkLod",
        { { "input", "source" }, { "output", "lod" }, { "type", "esz" }, { "maxChunkCounts", 128 },
            { "levels", levels } },
        context, { "source" }
    );
    const auto files = std::get<std::vector<pipeline::SingleFile>>(context.input({ { "input", "lod" } }));
    const auto meta = Json::parse(std::get<std::string>(files[0].content));
    std::vector<splat::Splat> originals;
    for (size_t i = 1; i < files.size(); ++i) {
        originals.push_back(*std::get<pipeline::SplatPtr>(files[i].content));
    }
    size_t count = 0;
    for (const auto& node : meta.at("tree")) {
        count += node.at("lods")[3].at("count").get<size_t>();
    }
    task("ExtractLodLevel", { { "input", "lod" }, { "output", "interactiveL3" }, { "level", 3 } }, context);
    require(get(context, "interactiveL3")->size() == count, "Interactive count is not the sum of level 3 intervals");
    task(
        "Modify",
        { { "input", "interactiveL3" }, { "output", "interactivePick" }, { "rgba", { 0, 0, 0, 1 } },
            { "maxShDegree", 0 } },
        context, { "interactiveL3" }
    );
    require(get(context, "interactivePick")->sh_degree == 0, "Interactive data retained SH bands");
    const auto& pick = *get(context, "interactivePick");
    for (size_t i = 0; i < pick.size(); ++i) {
        require(
            pick.attribute(i, splat::Red) == 0 && pick.attribute(i, splat::Green) == 0 &&
                pick.attribute(i, splat::Blue) == 0 && pick.opacity(i) == 1,
            "Interactive RGBA differs"
        );
    }
    task(
        "Write",
        { { "input", "interactivePick" }, { "output", directory / "interactive.esz" }, { "highPrecision", false } },
        context, { "interactivePick" }
    );
    for (const auto output : { "low-lod", "high-lod", "repeated-high" }) {
        task(
            "Write",
            { { "input", "lod" }, { "output", directory / output },
                { "highPrecision", std::string_view(output) != "low-lod" }, { "enableMortonSort", true } },
            context
        );
        require(io::read_json(directory / output / "lod-meta.json") == meta, "Sequential Write changed LOD metadata");
        for (size_t i = 1; i < files.size(); ++i) {
            equal_data(*std::get<pipeline::SplatPtr>(files[i].content), originals[i - 1]);
        }
    }
    const auto interactive = io::read_splat(directory / "interactive.esz");
    require(interactive.size() == count && interactive.sh_degree == 0, "Interactive ESZ count or SH differs");
    for (size_t i = 1; i < files.size(); ++i) {
        require(
            esz_meta(directory / "low-lod" / files[i].name).at("layout") == "low", "Low precision output layout differs"
        );
        require(
            esz_meta(directory / "high-lod" / files[i].name).at("layout") == "high",
            "High precision output layout differs"
        );
        const auto low = io::read_splat(directory / "low-lod" / files[i].name);
        const auto high = io::read_splat(directory / "high-lod" / files[i].name);
        equal_data(high, io::read_splat(directory / "repeated-high" / files[i].name));
        const auto& original = originals[i - 1];
        require(
            low.size() == original.size() && high.size() == original.size() && low.sh_degree == 3 &&
                high.sh_degree == 3,
            "Bundle encoding changed count or SH degree"
        );
        auto order = splat::morton_order(original);
        if (files[i].preserve_order) {
            std::iota(order.begin(), order.end(), 0);
        }
        for (size_t row = 0; row < high.size(); ++row) {
            for (size_t c = 0; c < original.attribute_count(); ++c) {
                const auto expected = original.attribute(order[row], c);
                require(
                    std::abs(high.attribute(row, c) - expected) < 0.003,
                    "High ESZ exceeds quantization tolerance or reordered an interval"
                );
                // Low ESZ quantizes SH1 in 1/16 steps and SH2/3 in 1/8 steps,
                // following an initial 1/128 rounding step.
                const double tolerance = c < splat::ShOffset ? 0.02 : c < splat::ShOffset + 9 ? 0.0352
                                                                                              : 0.0665;
                require(
                    std::abs(low.attribute(row, c) - expected) < tolerance,
                    "Low ESZ exceeds its quantization tolerance"
                );
            }
        }
    }
    task("ExtractLodLevel", { { "input", "lod" }, { "output", "after-writes" }, { "level", 3 } }, context, { "lod" });
    require(get(context, "after-writes")->size() == count, "Write consumed the LOD resource");
    rejects([&] { context.input({ { "input", "lod" } }); });
}
void preserve_order_contract(const std::filesystem::path& directory) {
    auto source = cloud(3, 0);
    for (size_t i = 0; i < 3; ++i) {
        source->set_mean(i, { static_cast<float>((i + 2) % 3), 0, 0 });
    }
    const auto original = *source;
    pipeline::TaskContext context;
    for (const bool preserve : { false, true }) {
        put_resource(context, "bundle", std::vector<pipeline::SingleFile> { { "order.esz", source, preserve } });
        const auto output = directory / (preserve ? "preserved" : "sorted");
        task(
            "Write",
            { { "input", "bundle" }, { "output", output }, { "highPrecision", true }, { "enableMortonSort", true } },
            context
        );
        const auto decoded = io::read_splat(output / "order.esz");
        for (size_t i = 0; i < 3; ++i) {
            require(
                decoded.mean(i).x() == static_cast<float>(preserve ? (i + 2) % 3 : i),
                "Write ignored preserve_order or Morton sorting"
            );
        }
        equal_data(*source, original);
    }
}
void lod_voxel_contracts(const std::filesystem::path& directory) {
    const auto source_path = directory / "voxel-source.esz";
    io::write_splat(source_path, *cloud(64, 0));
    io::write_splat(directory / "other-source.esz", *cloud(32, 0, 10));
    pipeline::TaskContext context;
    task("Read", { { "inputs", { source_path } }, { "output", "source" } }, context);
    task(
        "AutoChunkLod",
        { { "input", "source" }, { "output", "lod" }, { "type", "esz" },
            { "levels", Json::array({ { { "precision", 1 }, { "scaleBoost", 1 } } }) } },
        context
    );
    const auto first = directory / "first/lod";
    task("Write", { { "input", "lod" }, { "output", first } }, context);
    require(!io::read_json(first / "lod-meta.json").contains("voxels"), "LOD without voxel output must omit voxels");
    task("AutoLod", { { "input", "source" }, { "output", "simple" }, { "ratio", 0.5 } }, context, { "source" });
    task("Select", { { "input", "simple" }, { "output", "simple" }, { "indices", { 0, 2, 4, 6 } } }, context);
    // Exercise the successful voxel writer's handoff without requiring a GPU
    // in the CPU test suite. GPU integration also runs the actual Voxel task.
    const auto voxel = [&](const char* input, const std::filesystem::path& output) {
        std::filesystem::create_directories(output);
        save_json(output / "voxel-meta.json", { { "version", "1.2" } });
        context.record_voxel({ { "input", input }, { "output", output } });
    };
    voxel("simple", directory / "voxels/full");
    voxel("simple", directory / "voxels/./full");
    require(
        same_paths(
            io::read_json(first / "lod-meta.json").at("voxels"), Json::array({ "../../voxels/full/voxel-meta.json" })
        ),
        "Simplified input, late voxel output, or duplicate output association failed"
    );
    const auto second = directory / "copies/deep/lod";
    task("Write", { { "input", "lod" }, { "output", second } }, context);
    require(
        same_paths(
            io::read_json(second / "lod-meta.json").at("voxels"),
            Json::array({ "../../../voxels/full/voxel-meta.json" })
        ),
        "Repeated Write reused a relative path from another output directory"
    );
    const auto& files = std::get<std::vector<pipeline::SingleFile>>(context.input({ { "input", "lod" } }));
    require(
        !Json::parse(std::get<std::string>(files[0].content)).contains("voxels"),
        "Write mutated the in-memory LOD metadata"
    );
    task("ExtractLodLevel", { { "input", "lod" }, { "output", "level" }, { "level", 0 } }, context, { "lod" });
    voxel("level", first / "collision");
    const Json expected = Json::array({ "collision/voxel-meta.json", "../../voxels/full/voxel-meta.json" });
    require(
        same_paths(io::read_json(first / "lod-meta.json").at("voxels"), expected),
        "Extracted LOD level lost its source after releasing the bundle"
    );
    const auto metadata_path = first / "lod-meta.json";
    auto metadata = io::read_json(metadata_path);
    std::reverse(metadata["voxels"].begin(), metadata["voxels"].end());
    save_json(metadata_path, metadata);
    const auto unchanged = io::read_bytes(metadata_path);
    voxel("level", first / "collision");
    require(
        io::read_bytes(metadata_path) == unchanged, "Unchanged voxel paths rewrote metadata because of array order"
    );
    metadata["voxels"][1] = metadata["voxels"][0];
    save_json(metadata_path, metadata);
    voxel("level", first / "collision");
    require(
        same_paths(io::read_json(metadata_path).at("voxels"), expected),
        "Duplicate voxel paths prevented metadata repair"
    );
    task("Read", { { "inputs", { directory / "./voxel-source.esz" } }, { "output", "read-again" } }, context);
    voxel("read-again", directory / "voxels/read-again");
    require(
        io::read_json(first / "lod-meta.json").at("voxels").size() == 3,
        "Reading the same normalized input lost voxel associations"
    );
    task("Read", { { "inputs", { directory / "other-source.esz" } }, { "output", "simple" } }, context);
    voxel("simple", directory / "voxels/other");
    require(
        io::read_json(first / "lod-meta.json").at("voxels").size() == 3,
        "Reusing a resource name associated unrelated inputs"
    );
    voxel("simple", directory / "voxels/full");
    require(
        io::read_json(first / "lod-meta.json").at("voxels").size() == 2,
        "Overwritten voxel output kept its previous source"
    );
    voxel("simple", first / "collision");
    voxel("simple", directory / "voxels/read-again");
    require(
        !io::read_json(first / "lod-meta.json").contains("voxels") &&
            !io::read_json(second / "lod-meta.json").contains("voxels"),
        "LOD metadata retained references after all associated outputs were overwritten"
    );
}
void read_mixed_sh(const std::filesystem::path& directory) {
    const auto low = directory / "sh1.ply", high = directory / "sh4.ply";
    io::write_splat(low, *cloud(1, 1));
    io::write_splat(high, *cloud(1, 4));
    pipeline::TaskContext context;
    task("Read", { { "inputs", { low, high } }, { "output", "mixed" } }, context);
    require(get(context, "mixed")->sh_degree == 1, "Read must merge at the lowest input SH degree");
}
void read_source_order_contracts(const std::filesystem::path& directory) {
    const auto first = directory / "source-order-a.esz", second = directory / "source-order-b.esz";
    io::write_splat(first, *cloud(2, 0));
    io::write_splat(second, *cloud(1, 0, 100));
    pipeline::TaskContext context;
    const Json inputs = Json::array({ first, second });
    task("Read", { { "inputs", inputs }, { "output", "ordered" } }, context);
    const auto meta_path = directory / "source-order-lod.json";
    save_json(meta_path, Json::object());
    context.record_lod_metadata({ { "input", "ordered" } }, meta_path);
    const auto voxel = [&](const char* input, const char* name) {
        const auto output = directory / name;
        std::filesystem::create_directories(output);
        save_json(output / "voxel-meta.json", { { "version", "1.2" } });
        context.record_voxel({ { "input", input }, { "output", output } });
    };

    task("Read", { { "inputs", { inputs[1], inputs[0] } }, { "output", "reversed" } }, context);
    const auto& ordered = *get(context, "ordered");
    const auto& reversed = *get(context, "reversed");
    require(
        ordered.block_counts == std::vector<size_t> { 2, 1 } && reversed.block_counts == std::vector<size_t> { 1, 2 },
        "Read did not retain input-block order"
    );
    equal_point(ordered.get(0), reversed.get(1));
    equal_point(ordered.get(1), reversed.get(2));
    equal_point(ordered.get(2), reversed.get(0));
    voxel("reversed", "source-order-reversed");
    require(!io::read_json(meta_path).contains("voxels"), "Reversed Read inputs shared a source");

    task("Read", { { "inputs", { inputs[0], inputs[1], inputs[0] } }, { "output", "repeated" } }, context);
    voxel("repeated", "source-order-repeated");
    require(!io::read_json(meta_path).contains("voxels"), "Repeated Read inputs were ignored in source identity");

    // Source identity must survive resource release and normalized path spellings.
    context.begin_task({ "ordered" });
    context.finish_task();
    task("Read", { { "inputs", inputs }, { "output", "same" } }, context);
    voxel("same", "source-order-same");
    const Json expected = Json::array({ "source-order-same/voxel-meta.json" });
    require(
        same_paths(io::read_json(meta_path).at("voxels"), expected), "Identical ordered Read inputs lost their source"
    );
    task(
        "Read",
        { { "inputs", { directory / "." / first.filename(), directory / "." / second.filename() } },
            { "output", "normalized" } },
        context
    );
    voxel("normalized", "source-order-same");
    require(
        same_paths(io::read_json(meta_path).at("voxels"), expected), "Normalized ordered Read inputs lost their source"
    );
}
void filter_contracts(const std::filesystem::path& directory) {
    pipeline::TaskContext context;
    const auto filter_task = pipeline::create_task("Filter");
    require(
        !filter_task->requires_gpu({ { "mode", "cluster" } }, context) &&
            !filter_task->requires_gpu({ { "mode", "floaters" } }, context),
        "Voxel filters must be runnable without a GPU"
    );
    auto data = cloud(5, 2);
    const std::array<float, 5> x { 0.0625f, 0.064f, 0.5625f, 1.0625f, 1.1875f };
    const std::array<float, 5> alpha { 0.8f, 0.001f, 0.05f, 0.6f, 0.08f };
    for (size_t i = 0; i < x.size(); ++i) {
        data->set_mean(i, { x[i], 0.0625f, 0.0625f });
        data->set_scale(i, { i == 4 ? 0.0625f : 0.003f, 0.003f, 0.003f });
        data->set_opacity(i, alpha[i]);
    }
    data->compute_bounding_box();
    put_resource(context, "source", data);
    auto filter = [&](Json mode, Json options, std::string input = "source", std::string output = "filtered") {
        options["mode"] = mode;
        options["input"] = input;
        options["output"] = output;
        task("Filter", options, context);
    };
    const auto check = [&](std::vector<uint32_t> rows, const char* name = "filtered") {
        const auto& result = *get(context, name);
        equal_data(result, data->select(rows));
        single_block(result);
    };
    filter("BoX", { { "box", { { "min", { x[0], 0, 0 } }, { "max", { x[1], 1, 1 } } } } });
    check({ 0, 1 });
    filter(1, { { "sphere", { { "center", { x[0], 0.0625, 0.0625 } }, { "radius", 0.5 } } } });
    check({ 0, 1 }); // The point at exactly radius is outside.
    filter(
        1,
        { { "sphere", { { "center", { { "z", 0.0625f }, { "x", x[2] }, { "y", 0.0625f } } }, { "radius", 0.01f } } } }
    );
    check({ 2 }); // Object coordinates follow axis names regardless of key order.
    filter("box", { { "box", { { "min", { 0, 0, 0 } } } } });
    require(get(context, "filtered") == data, "Incomplete Box must pass through");
    filter("Sphere", Json::object());
    require(get(context, "filtered") == data, "Missing Sphere must pass through");
    rejects([&] { filter(4, Json::object()); });
    rejects([&] { filter("sphere", { { "sphere", { { "center", { 0, 0 } }, { "radius", 1 } } } }); });
    rejects([&] { pipeline::create_task("filter"); });

    const auto output = directory / "filter-voxel";
    task(
        "Voxel",
        { { "input", "source" }, { "output", output }, { "backend", "cpu" }, { "voxelResolution", 0.125 },
            { "opacityCutoff", 0.1 }, { "filterCluster", false }, { "autoDenseBox", false } },
        context
    );
    const auto meta = io::read_bytes(output / "voxel-meta.json"), binary = io::read_bytes(output / "voxel.bin");
    const Json input { { "input", "source" } };
    const voxel::GridSpec spec { 0.125f, 0.1f };
    const auto grid = context.find_grid(input, spec);
    require(grid != nullptr, "Voxel did not publish its occupancy in memory");
    require(
        context.find_grid(input, { 0.25f, 0.1f }) == grid && !context.find_grid(input, { 0.0625f, 0.1f }),
        "Filter must accept finer occupancy and reject coarser occupancy"
    );
    const auto second_output = directory / "coarser-voxel";
    task(
        "Voxel",
        { { "input", "source" }, { "output", second_output }, { "backend", "cpu" }, { "voxelResolution", 0.25 },
            { "opacityCutoff", 0.1 }, { "filterCluster", false }, { "autoDenseBox", false } },
        context
    );
    const auto coarser = context.find_grid(input, { 0.25f, 0.1f });
    require(
        coarser && coarser != grid && context.find_grid(input, { 0.5f, 0.1f }) == coarser &&
            context.find_grid(input, { 0.1875f, 0.1f }) == grid && !context.find_grid(input, { 0.5f, 0.2f }),
        "Cache selection must prefer exact, then closest finer, and match the opacity cutoff"
    );
    const Json floaters { { "floaters", { { "voxelResolution", 0.125 } } } };
    filter(3, floaters);
    check({ 0, 1, 3, 4 }); // Isolated strong point, faint center, two-sigma tail.
    filter("FLOATERS", { { "floaters", { { "voxelResolution", 0.125 }, { "minContribution", 0.02 } } } });
    check({ 0, 1, 3 });
    filter(
        "cLuStEr", { { "cluster", { { "voxelResolution", 0.125 }, { "opacityCutoff", 0.1 } } } }, "source", "cluster"
    );
    check({ 0, 1 }, "cluster");
    require(context.find_grid({ { "input", "cluster" } }, spec) == grid, "Filter lost its ancestor grid");
    filter("floaters", floaters, "cluster");
    check({ 0, 1 });
    filter(3, { { "floaters", { { "voxelResolution", 0.125 }, { "opacityCutoff", 0.2 } } } }, "cluster");
    const voxel::GridSpec other { 0.125f, 0.2f };
    require(context.find_grid({ { "input", "filtered" } }, other) != nullptr, "Opacity mismatch did not build a grid");
    require(
        !context.find_grid(input, other) && context.find_grid(input, spec) == grid, "Child grid leaked into its parent"
    );
    filter("floaters", Json::object(), "cluster");
    require(
        context.find_grid({ { "input", "filtered" } }, { 0.05f, 0.1f }) != nullptr,
        "Resolution mismatch did not build a grid"
    );
    require(
        io::read_bytes(output / "voxel-meta.json") == meta && io::read_bytes(output / "voxel.bin") == binary,
        "Filter overwrote explicit voxel files"
    );
    // A collision export can cover only a fraction of an otherwise matching input.
    const voxel::GridSpec cropped_spec { 0.0625f, 0.1f };
    task(
        "Voxel",
        { { "input", "source" }, { "output", directory / "cropped" }, { "backend", "cpu" },
            { "voxelResolution", 0.0625 }, { "filterCluster", false }, { "autoDenseBox", false },
            { "box", { { "minCorner", { -1, -1, -1 } }, { "maxCorner", { 0.5, 1, 1 } } } } },
        context
    );
    require(!context.find_grid(input, cropped_spec), "A cropped Voxel grid was published as complete occupancy");
    filter("floaters", { { "floaters", { { "voxelResolution", 0.0625 } } } });
    {
        const auto& filtered_cloud = *get(context, "filtered");
        bool has_strong = false;
        for (size_t i = 0; i < filtered_cloud.size(); ++i) {
            if (filtered_cloud.mean(i).x() == x[3]) {
                has_strong = true;
                break;
            }
        }
        require(has_strong, "Full-scene Filter lost the strong Gaussian outside the collision crop");
    }

    // The coarse stage covers the original input. After cluster selection the
    // fine collision grid only describes the selected component.
    const voxel::GridSpec coarse { 0.125f, 0.15f }, fine { 0.0625f, 0.3f };
    task(
        "Voxel",
        { { "input", "source" }, { "output", directory / "prefiltered" }, { "backend", "cpu" },
            { "voxelResolution", 0.0625 }, { "opacityCutoff", 0.3 }, { "autoDenseBox", false },
            { "filterCluster", { { "voxelResolution", 0.125 }, { "opacityCutoff", 0.15 },
                                   { "seed", { { "x", 0 }, { "y", 0 }, { "z", 0 } } } } } },
        context
    );
    require(
        context.find_grid(input, coarse) && !context.find_grid(input, fine),
        "Voxel retained occupancy from the wrong side of cluster selection"
    );
    put_resource(context, "unrelated", cloud(1, 0));
    require(!context.find_grid({ { "input", "unrelated" } }, spec), "Unrelated resource reused a grid");
    task("Modify", { { "input", "source" }, { "output", "modified" }, { "rgba", { { "a", 0.0 } } } }, context);
    require(
        !context.find_grid(input, spec) && context.find_grid({ { "input", "cluster" } }, spec) == grid,
        "In-place opacity edit invalidated the wrong lineage"
    );
}

void reread_filter_grid_contract(const std::filesystem::path& directory) {
    const auto path = directory / "grid-input.ply";
    const Json config { { "inputs", { path } }, { "output", "source" } };
    const Json input { { "input", "source" } };
    const voxel::GridSpec spec { 0.125f, 0.1f };
    pipeline::TaskContext context;
    auto data = cloud(8, 0);
    io::write_splat(path, *data);
    task("Read", config, context);
    task(
        "Voxel",
        { { "input", "source" }, { "output", directory / "reread-voxel" }, { "backend", "cpu" },
            { "voxelResolution", 0.125 }, { "filterCluster", false }, { "autoDenseBox", false } },
        context
    );
    const auto grid = context.find_grid(input, spec);
    require(grid != nullptr, "Missing initial Read grid");
    // The path, file size and timestamp can all stay equal across a rewrite.
    const auto stamp = std::filesystem::last_write_time(path);
    auto reread = [&] {
        io::write_splat(path, *data);
        std::filesystem::last_write_time(path, stamp);
        task("Read", config, context);
    };
    data->set_attribute(0, splat::Red, data->attribute(0, splat::Red) + 1);
    reread();
    require(context.find_grid(input, spec) == grid, "Color-only edit discarded reusable occupancy");
    data->set_attribute(0, splat::X, data->attribute(0, splat::X) + 10);
    reread();
    require(!context.find_grid(input, spec), "Rewritten input reused stale occupancy");
}
void skeleton_lod_contracts() {
    pipeline::TaskContext context;
    auto empty = std::make_shared<splat::Splat>(0, 0);
    put_resource(context, "empty", empty);
    task("SkeletonLod", { { "input", "empty" }, { "output", "empty-out" }, { "ratio", 1.0 }, { "counts", 10 } }, context);
    require(get(context, "empty-out")->size() == 0, "SkeletonLod must preserve empty input");

    // Three coarse cells with equal counts (ties broken by first-appearance order) plus
    // one dense coarse cell whose Pass 2 subgroups exceed its quota and require tie-broken truncation.
    auto source = std::make_shared<splat::Splat>(24, 2);
    auto set_point = [&](size_t idx, Eigen::Vector3f mean, float r, float g, float b, float a) {
        source->set_mean(idx, mean);
        source->set_scale(idx, { 0.1f, 0.1f, 0.1f });
        source->set_rotation(idx, Eigen::Quaternionf::Identity());
        source->set_attribute(idx, splat::Red, r);
        source->set_attribute(idx, splat::Green, g);
        source->set_attribute(idx, splat::Blue, b);
        source->set_opacity(idx, a);
    };
    // Dense coarse cell at x in [0, 0.018] (all map to coarse cell (0,0,0) with scale=50):
    // 18 points split across subcells inside [0, 0.018]^3 so Pass 2 splits and truncates.
    for (size_t i = 0; i < 18; ++i) {
        set_point(
            i,
            { static_cast<float>(i % 3) * 0.006f, static_cast<float>((i / 3) % 3) * 0.006f,
                static_cast<float>(i / 9) * 0.006f },
            0.1f + static_cast<float>(i) * 0.02f, 0.2f, 0.3f, 0.5f + static_cast<float>(i) * 0.01f
        );
    }
    // Three separated coarse cells of 2 points each (distinct coarse X = 50, 100, 150).
    set_point(18, { 1.0f, 0.0f, 0.0f }, 0.2f, 0.4f, 0.6f, 0.8f);
    set_point(19, { 1.005f, 0.0f, 0.0f }, 0.4f, 0.6f, 0.8f, 0.6f);
    set_point(20, { 2.0f, 0.0f, 0.0f }, 0.1f, 0.2f, 0.3f, 0.4f);
    set_point(21, { 2.005f, 0.0f, 0.0f }, 0.3f, 0.4f, 0.5f, 0.6f);
    set_point(22, { 3.0f, 0.0f, 0.0f }, 0.5f, 0.5f, 0.5f, 0.5f);
    set_point(23, { 3.005f, 0.0f, 0.0f }, 0.7f, 0.7f, 0.7f, 0.7f);
    source->block_offsets = { 0 };
    source->block_counts = { source->size() };
    source->compute_bounding_box();
    put_resource(context, "source", source);

    task("SkeletonLod", { { "input", "source" }, { "output", "reduced" }, { "ratio", 1.0 }, { "counts", 4 } }, context);
    const auto& reduced = *get(context, "reduced");
    require(reduced.size() == 4 && reduced.sh_degree == 0, "SkeletonLod did not respect target count or SH0 output");
    for (size_t i = 0; i < reduced.size(); ++i) {
        const auto s = reduced.scale(i);
        const auto q = reduced.rotation(i);
        require(
            s.x() == 0.005f && s.y() == 0.0f && s.z() == 0.005f && q.w() == 1.0f && q.x() == 0.0f && q.y() == 0.0f &&
                q.z() == 0.0f,
            "SkeletonLod altered fixed loading-LOD scale or rotation layout"
        );
    }
    // Check determinism across repeated runs and exact averaging on the first 2-point coarse cell when untruncated.
    task(
        "SkeletonLod", { { "input", "source" }, { "output", "reduced-repeat" }, { "ratio", 1.0 }, { "counts", 4 } },
        context
    );
    equal_data(reduced, *get(context, "reduced-repeat"));

    task(
        "SkeletonLod", { { "input", "source" }, { "output", "full-groups" }, { "ratio", 1.0 }, { "counts", 24 } },
        context
    );
    const auto& full = *get(context, "full-groups");
    require(full.size() >= 4, "SkeletonLod dropped coarse cells when target exceeded group count");
    bool matched_cell_one = false;
    for (size_t i = 0; i < full.size(); ++i) {
        if (std::abs(full.mean(i).x() - 1.0025f) < 1e-5f) {
            matched_cell_one =
                std::abs(full.attribute(i, splat::Red) - 0.3f) < 1e-5f && std::abs(full.opacity(i) - 0.7f) < 1e-5f;
            break;
        }
    }
    require(matched_cell_one, "SkeletonLod attribute averaging mismatched expected group mean");
}
} // namespace

int main() {
    const auto directory =
        std::filesystem::temp_directory_path() /
        ("splat-data-tasks-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(this->path, error);
        }
    } cleanup { directory };
    try {
        modify_block_contracts(directory);
        modify_contracts(directory);
        select_contracts(directory);
        filter_contracts(directory);
        reread_filter_grid_contract(directory);
        skeleton_lod_contracts();
        replace_contracts();
        extract_contracts();
        read_mixed_sh(directory);
        shared_lod_contracts(directory);
        preserve_order_contract(directory);
        lod_voxel_contracts(directory);
        read_source_order_contracts(directory);
        std::cout << "Pipeline data tasks preserve attributes, ownership, indices, and LOD intervals\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
