module;
#include <nlohmann/json.hpp>
export module splat_transform.third_party.json;

#define SPLAT_TRANSFORM_NLOHMANN_ABI_NAMESPACE \
    NLOHMANN_JSON_NAMESPACE_CONCAT(NLOHMANN_JSON_ABI_TAGS, NLOHMANN_JSON_NAMESPACE_VERSION)

export namespace nlohmann {
inline namespace SPLAT_TRANSFORM_NLOHMANN_ABI_NAMESPACE {
using NLOHMANN_JSON_NAMESPACE::adl_serializer;
using NLOHMANN_JSON_NAMESPACE::basic_json;
using NLOHMANN_JSON_NAMESPACE::json;
using NLOHMANN_JSON_NAMESPACE::json_pointer;
using NLOHMANN_JSON_NAMESPACE::ordered_json;
using NLOHMANN_JSON_NAMESPACE::ordered_map;
using NLOHMANN_JSON_NAMESPACE::to_string;
} // namespace SPLAT_TRANSFORM_NLOHMANN_ABI_NAMESPACE
} // namespace nlohmann

#undef SPLAT_TRANSFORM_NLOHMANN_ABI_NAMESPACE
