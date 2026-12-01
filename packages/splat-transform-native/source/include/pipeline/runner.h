#pragma once
#include <io/json.h>
#include <pipeline/path_resolver.h>
#include <splat/splat.h>
#include <filesystem>

namespace splat_transform::pipeline {
void run(const io::Json& pipeline, const std::filesystem::path& pipeline_file = {});
bool modify(splat::Splat& data, const io::Json& config, const PathResolver& paths = PathResolver());
} // namespace splat_transform::pipeline
