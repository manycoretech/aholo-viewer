cmake_minimum_required(VERSION 4.5)
include("${CMAKE_CURRENT_LIST_DIR}/shader-inputs.cmake")

if(NOT DEFINED SHADER_ENABLE_DXIL OR SHADER_ENABLE_DXIL STREQUAL "")
    if(CMAKE_HOST_WIN32)
        set(SHADER_ENABLE_DXIL ON)
    else()
        set(SHADER_ENABLE_DXIL OFF)
    endif()
endif()

if(NOT DEFINED DXC_EXECUTABLE OR DXC_EXECUTABLE STREQUAL "")
    if(DEFINED ENV{DXC_EXECUTABLE} AND NOT "$ENV{DXC_EXECUTABLE}" STREQUAL "")
        set(DXC_EXECUTABLE "$ENV{DXC_EXECUTABLE}")
    else()
        set(DXC_EXECUTABLE dxc)
    endif()
endif()
find_program(SHADER_DXC NAMES "${DXC_EXECUTABLE}" NO_CACHE)
if(NOT SHADER_DXC)
    message(FATAL_ERROR
        "DXC was not found. Install a SPIR-V-enabled DXC and put it on PATH, set DXC_EXECUTABLE, or pass -DDXC_EXECUTABLE=/path/to/dxc before -P.")
endif()
if(NOT COMPUTE_SHADERS OR NOT EXISTS "${SHADER_DIRECTORY}/cluster.hlsl")
    message(FATAL_ERROR "Expected HLSL shaders, including cluster.hlsl, in ${SHADER_DIRECTORY}")
endif()

set(SHADER_TEMP_ROOT "${SHADER_OUTPUT_DIR}")
string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef SHADER_TEMP_ID)
set(SHADER_TEMP_DIRECTORY "${SHADER_TEMP_ROOT}/.shader-compile-${SHADER_TEMP_ID}")
file(MAKE_DIRECTORY "${SHADER_TEMP_DIRECTORY}")

function(clean_shader_temp)
    cmake_path(IS_PREFIX SHADER_TEMP_ROOT "${SHADER_TEMP_DIRECTORY}" NORMALIZE IS_TEMP_CHILD)
    if(NOT IS_TEMP_CHILD OR SHADER_TEMP_DIRECTORY STREQUAL SHADER_TEMP_ROOT)
        message(FATAL_ERROR "Refusing to remove a directory outside the shader build directory.")
    endif()
    file(REMOVE_RECURSE "${SHADER_TEMP_DIRECTORY}")
endfunction()

function(parse_workgroup_size SOURCE OUT_X OUT_Y OUT_Z)
    file(READ "${SOURCE}" SOURCE_TEXT)
    if(NOT SOURCE_TEXT MATCHES "\\[numthreads\\([ \t]*([A-Za-z0-9_]+)[ \t]*,[ \t]*([A-Za-z0-9_]+)[ \t]*,[ \t]*([A-Za-z0-9_]+)[ \t]*\\)\\]")
        clean_shader_temp()
        message(FATAL_ERROR "Missing [numthreads(x, y, z)] in ${SOURCE}")
    endif()
    set(DIMS "${CMAKE_MATCH_1};${CMAKE_MATCH_2};${CMAKE_MATCH_3}")
    set(PARSED)
    foreach(DIM IN LISTS DIMS)
        if(DIM STREQUAL "LINEAR_GROUP_SIZE")
            set(DIM "128")
        endif()
        if(NOT DIM MATCHES "^[1-9][0-9]*$")
            clean_shader_temp()
            message(FATAL_ERROR "Unsupported numthreads dimension '${DIM}' in ${SOURCE}")
        endif()
        list(APPEND PARSED "${DIM}")
    endforeach()
    list(GET PARSED 0 X)
    list(GET PARSED 1 Y)
    list(GET PARSED 2 Z)
    set(${OUT_X} "${X}" PARENT_SCOPE)
    set(${OUT_Y} "${Y}" PARENT_SCOPE)
    set(${OUT_Z} "${Z}" PARENT_SCOPE)
endfunction()

function(compile_dxc_bytes LABEL SOURCE OUTPUT_FILE OUT_BYTES)
    execute_process(
        COMMAND "${SHADER_DXC}" ${ARGN} -Fo "${OUTPUT_FILE}" "${SOURCE}"
        RESULT_VARIABLE DXC_RESULT)
    if(NOT DXC_RESULT STREQUAL "0")
        clean_shader_temp()
        message(FATAL_ERROR "DXC failed for ${LABEL}: ${DXC_RESULT}")
    endif()
    file(READ "${OUTPUT_FILE}" SHADER_HEX HEX)
    string(REGEX REPLACE "(..)" "B{0x\\1}," SHADER_BYTES "${SHADER_HEX}")
    set(${OUT_BYTES} "${SHADER_BYTES}" PARENT_SCOPE)
endfunction()

function(compile_shader NAME SOURCE)
    cmake_parse_arguments(PARSE_ARGN ARG "SKIP_DXIL" "SPEC_MACRO;SPEC_ID;SPEC_DEFAULT" "SPEC_VALUES;EXTRA_DEFINES")
    message(STATUS "Compiling ${NAME}")
    parse_workgroup_size("${SOURCE}" WG_X WG_Y WG_Z)

    compile_dxc_bytes("${NAME} (SPIR-V)" "${SOURCE}" "${SHADER_TEMP_DIRECTORY}/${NAME}.spv" SPIRV_BYTES
        ${SHADER_DXC_SPIRV_OPTIONS} ${ARG_EXTRA_DEFINES})

    set(EMIT_DXIL FALSE)
    if(SHADER_ENABLE_DXIL AND NOT ARG_SKIP_DXIL)
        set(EMIT_DXIL TRUE)
    endif()

    if(EMIT_DXIL)
        set(ANY_BACKEND_GUARD "#if defined(SPLAT_TRANSFORM_BACKEND_VULKAN) || defined(SPLAT_TRANSFORM_BACKEND_D3D12)")
    else()
        set(ANY_BACKEND_GUARD "#ifdef SPLAT_TRANSFORM_BACKEND_VULKAN")
    endif()

    set(PRIVATE_CHUNK "${ANY_BACKEND_GUARD}\nusing B = std::byte;\n#endif\n\n")
    string(APPEND PRIVATE_CHUNK "#ifdef SPLAT_TRANSFORM_BACKEND_VULKAN\n")
    string(APPEND PRIVATE_CHUNK "alignas(4) constexpr std::byte ${NAME}_spirv[] = { ${SPIRV_BYTES} };\n")
    string(APPEND PRIVATE_CHUNK "#endif\n")

    if(EMIT_DXIL)
        string(APPEND PRIVATE_CHUNK "#ifdef SPLAT_TRANSFORM_BACKEND_D3D12\n")
        if(ARG_SPEC_VALUES)
            set(VARIANT_INDEX 0)
            set(DEFAULT_SYMBOL "")
            set(VARIANT_ENTRIES "")
            foreach(VALUE IN LISTS ARG_SPEC_VALUES)
                compile_dxc_bytes("${NAME} (DXIL ${ARG_SPEC_MACRO}=${VALUE})" "${SOURCE}"
                    "${SHADER_TEMP_DIRECTORY}/${NAME}_v${VARIANT_INDEX}.dxil" DXIL_BYTES
                    ${SHADER_DXC_DXIL_OPTIONS} ${ARG_EXTRA_DEFINES} "-D${ARG_SPEC_MACRO}=${VALUE}u")
                string(APPEND PRIVATE_CHUNK "alignas(4) constexpr std::byte ${NAME}_dxil_v${VARIANT_INDEX}[] = { ${DXIL_BYTES} };\n")
                string(APPEND PRIVATE_CHUNK "constexpr gpu::SpecializationConstant ${NAME}_spec_v${VARIANT_INDEX}[] = { { ${ARG_SPEC_ID}u, ${VALUE}u } };\n")
                string(APPEND VARIANT_ENTRIES "    { ${NAME}_spec_v${VARIANT_INDEX}, ${NAME}_dxil_v${VARIANT_INDEX} },\n")
                if("${VALUE}" STREQUAL "${ARG_SPEC_DEFAULT}")
                    set(DEFAULT_SYMBOL "${NAME}_dxil_v${VARIANT_INDEX}")
                endif()
                math(INCREMENT VARIANT_INDEX)
            endforeach()
            if(NOT DEFAULT_SYMBOL)
                clean_shader_temp()
                message(FATAL_ERROR "Default specialization value ${ARG_SPEC_DEFAULT} missing from SPEC_VALUES for ${NAME}")
            endif()
            string(APPEND PRIVATE_CHUNK "constexpr gpu::ShaderVariant ${NAME}_dxil_variants[] = {\n${VARIANT_ENTRIES}};\n")
            set(DXIL_PAYLOAD_ENTRY "    { gpu::ShaderFormat::Dxil, ${DEFAULT_SYMBOL}, ${NAME}_dxil_variants },\n")
        else()
            compile_dxc_bytes("${NAME} (DXIL)" "${SOURCE}" "${SHADER_TEMP_DIRECTORY}/${NAME}.dxil" DXIL_BYTES
                ${SHADER_DXC_DXIL_OPTIONS} ${ARG_EXTRA_DEFINES})
            string(APPEND PRIVATE_CHUNK "alignas(4) constexpr std::byte ${NAME}_dxil[] = { ${DXIL_BYTES} };\n")
            set(DXIL_PAYLOAD_ENTRY "    { gpu::ShaderFormat::Dxil, ${NAME}_dxil, {} },\n")
        endif()
        string(APPEND PRIVATE_CHUNK "#endif\n")
    endif()

    string(APPEND PRIVATE_CHUNK "${ANY_BACKEND_GUARD}\n")
    string(APPEND PRIVATE_CHUNK "constexpr gpu::ShaderPayload ${NAME}_payloads[] = {\n")
    string(APPEND PRIVATE_CHUNK "#ifdef SPLAT_TRANSFORM_BACKEND_VULKAN\n")
    string(APPEND PRIVATE_CHUNK "    { gpu::ShaderFormat::Spirv, ${NAME}_spirv, {} },\n")
    string(APPEND PRIVATE_CHUNK "#endif\n")
    if(EMIT_DXIL)
        string(APPEND PRIVATE_CHUNK "#ifdef SPLAT_TRANSFORM_BACKEND_D3D12\n")
        string(APPEND PRIVATE_CHUNK "${DXIL_PAYLOAD_ENTRY}")
        string(APPEND PRIVATE_CHUNK "#endif\n")
    endif()
    string(APPEND PRIVATE_CHUNK "};\n")
    string(APPEND PRIVATE_CHUNK "#endif\n")

    set(LEAF_MODULE_TEMP "${SHADER_TEMP_DIRECTORY}/${NAME}.cppm")
    file(WRITE "${LEAF_MODULE_TEMP}"
"export module splat_transform.shaders.${NAME};

import std;
import splat_transform.gpu.backend;

// NOLINTBEGIN(readability-identifier-naming)
namespace splat_transform::shaders {

export extern const gpu::ShaderCode ${NAME};

${PRIVATE_CHUNK}
${ANY_BACKEND_GUARD}
constinit const gpu::ShaderCode ${NAME} { ${NAME}_payloads, { ${WG_X}u, ${WG_Y}u, ${WG_Z}u } };
#else
constinit const gpu::ShaderCode ${NAME} { {}, { ${WG_X}u, ${WG_Y}u, ${WG_Z}u } };
#endif

} // namespace splat_transform::shaders
// NOLINTEND(readability-identifier-naming)
")
endfunction()

set(SHADER_NON_STAMP_FILES)
set(STANDALONE_SHADER_COUNT 0)
set(AGGREGATOR_EXPORTS "")
foreach(SHADER IN LISTS COMPUTE_SHADERS)
    cmake_path(GET SHADER STEM LAST_ONLY NAME)
    string(APPEND AGGREGATOR_EXPORTS "export import splat_transform.shaders.${NAME};\n")
    if(NAME STREQUAL "cluster")
        continue()
    elseif(NAME STREQUAL "emeans_assign")
        compile_shader("${NAME}" "${SHADER}"
            SPEC_MACRO EMEANS_VEC_COLUMNS SPEC_ID 0 SPEC_DEFAULT 12 SPEC_VALUES 3 6 12 18)
    elseif(NAME STREQUAL "candidate_count")
        compile_shader("${NAME}" "${SHADER}"
            SPEC_MACRO CANDIDATE_MODE_VALUE SPEC_ID 0 SPEC_DEFAULT 0 SPEC_VALUES 0 1)
    elseif(NAME STREQUAL "candidate_scatter")
        compile_shader("${NAME}" "${SHADER}"
            SPEC_MACRO CANDIDATE_MODE_VALUE SPEC_ID 0 SPEC_DEFAULT 0 SPEC_VALUES 0 1 2 3)
    elseif(NAME STREQUAL "voxelize")
        compile_shader("${NAME}" "${SHADER}"
            SPEC_MACRO VOXEL_MODE_VALUE SPEC_ID 0 SPEC_DEFAULT 0 SPEC_VALUES 0 1)
    else()
        compile_shader("${NAME}" "${SHADER}")
    endif()
    list(APPEND SHADER_NON_STAMP_FILES "${NAME}.cppm")
    math(INCREMENT STANDALONE_SHADER_COUNT)
endforeach()

if(SHADER_ENABLE_DXIL)
    set(SHADER_TARGETS_STAMP "spirv dxil")
else()
    set(SHADER_TARGETS_STAMP "spirv")
endif()

set(CLUSTER_IMPORTS "")
set(CLUSTER_VARIANTS "")
set(CLUSTER_VARIANT_COUNT 0)
foreach(COLUMNS IN LISTS SHADER_CLUSTER_COLUMNS)
    foreach(TILE IN LISTS SHADER_CLUSTER_TILES)
        set(NAME "cluster_${COLUMNS}_${TILE}")
        math(EXPR SHARED_BYTES "${TILE} * (${COLUMNS} * 16 + 4)")
        set(CLUSTER_OPTIONS)
        if(SHARED_BYTES GREATER 32768)
            list(APPEND CLUSTER_OPTIONS SKIP_DXIL)
        endif()
        compile_shader("${NAME}" "${SHADER_DIRECTORY}/cluster.hlsl"
            ${CLUSTER_OPTIONS}
            EXTRA_DEFINES "-DVEC_COLUMNS=${COLUMNS}" "-DTILE_SIZE=${TILE}")
        list(APPEND SHADER_NON_STAMP_FILES "${NAME}.cppm")
        string(APPEND CLUSTER_IMPORTS "import splat_transform.shaders.${NAME};\n")
        string(APPEND CLUSTER_VARIANTS "    ClusterShader { \"${NAME}\", ${COLUMNS}u, ${TILE}u, ${NAME} },\n")
        math(INCREMENT CLUSTER_VARIANT_COUNT)
    endforeach()
endforeach()

set(CLUSTER_MODULE_TEMP "${SHADER_TEMP_DIRECTORY}/cluster.cppm")
file(WRITE "${CLUSTER_MODULE_TEMP}"
"export module splat_transform.shaders.cluster;

import std;
import splat_transform.gpu.backend;
${CLUSTER_IMPORTS}
// NOLINTBEGIN(readability-identifier-naming)
namespace splat_transform::shaders {

export struct ClusterShader {
    std::string_view name;
    std::uint32_t columns;
    std::uint32_t tile;
    const gpu::ShaderCode& code;
};

export extern const std::array<ClusterShader, ${CLUSTER_VARIANT_COUNT}> cluster_variants;

constinit const std::array<ClusterShader, ${CLUSTER_VARIANT_COUNT}> cluster_variants {{
${CLUSTER_VARIANTS}}};

} // namespace splat_transform::shaders
// NOLINTEND(readability-identifier-naming)
")
list(APPEND SHADER_NON_STAMP_FILES "cluster.cppm")

set(SHADER_STAMP_TEMP "${SHADER_TEMP_DIRECTORY}/shaders.cppm")
file(WRITE "${SHADER_STAMP_TEMP}"
"// shader-input-sha256: ${SHADER_INPUT_HASH}
// shader-targets: ${SHADER_TARGETS_STAMP}
export module splat_transform.shaders;

${AGGREGATOR_EXPORTS}")

# Publish leaf modules first and the stamp aggregator last; unchanged outputs keep their timestamps.
foreach(MODULE_FILE IN LISTS SHADER_NON_STAMP_FILES)
    file(COPY_FILE "${SHADER_TEMP_DIRECTORY}/${MODULE_FILE}" "${SHADER_OUTPUT_DIR}/${MODULE_FILE}" ONLY_IF_DIFFERENT)
endforeach()
file(COPY_FILE "${SHADER_STAMP_TEMP}" "${GENERATED_SHADER_STAMP_MODULE}" ONLY_IF_DIFFERENT)

set(EXPECTED_SHADER_MODULE_NAMES)
foreach(SHADER_MODULE IN LISTS GENERATED_SHADER_MODULES)
    cmake_path(GET SHADER_MODULE FILENAME SHADER_MODULE_NAME)
    list(APPEND EXPECTED_SHADER_MODULE_NAMES "${SHADER_MODULE_NAME}")
endforeach()
file(GLOB EXISTING_SHADER_MODULES "${SHADER_OUTPUT_DIR}/*.cppm")
foreach(EXISTING_MODULE IN LISTS EXISTING_SHADER_MODULES)
    cmake_path(GET EXISTING_MODULE FILENAME EXISTING_MODULE_NAME)
    if(NOT EXISTING_MODULE_NAME IN_LIST EXPECTED_SHADER_MODULE_NAMES)
        file(REMOVE "${EXISTING_MODULE}")
    endif()
endforeach()

clean_shader_temp()
list(LENGTH GENERATED_SHADER_MODULES GENERATED_SHADER_MODULE_COUNT)
message(STATUS "Generated ${GENERATED_SHADER_MODULE_COUNT} shader modules in ${SHADER_OUTPUT_DIR} (${STANDALONE_SHADER_COUNT} shaders + ${CLUSTER_VARIANT_COUNT} cluster variants + cluster + aggregator, ${SHADER_TARGETS_STAMP})")
