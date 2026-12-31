include("${CMAKE_CURRENT_LIST_DIR}/shader-inputs.cmake")

# Reuse matching generated modules, including the Windows CI artifact, without DXC.
# Local builds generate shader modules only when any file is missing or out of date.
set(SHADER_GENERATION_HELP
    "Install a SPIR-V-enabled DXC on PATH, set the DXC_EXECUTABLE environment variable, or configure with -DDXC_EXECUTABLE=/path/to/dxc. Alternatively, download this revision's native-shader-modules CI artifact into ${SHADER_OUTPUT_DIR}.")
set(SHADER_REGENERATION_REASON "")
foreach(SHADER_MODULE IN LISTS GENERATED_SHADER_MODULES)
    if(NOT EXISTS "${SHADER_MODULE}")
        set(SHADER_REGENERATION_REASON "Missing shader module: ${SHADER_MODULE}")
        break()
    endif()
endforeach()

if(NOT SHADER_REGENERATION_REASON)
    file(STRINGS "${GENERATED_SHADER_STAMP_MODULE}" SHADER_INPUT_STAMP
        LIMIT_COUNT 1 REGEX "^// shader-input-sha256: ")
    if(NOT SHADER_INPUT_STAMP STREQUAL "// shader-input-sha256: ${SHADER_INPUT_HASH}")
        set(SHADER_REGENERATION_REASON "Shader modules are out of date for the current sources or generation scripts")
    endif()
endif()

if(NOT SHADER_REGENERATION_REASON)
    file(STRINGS "${GENERATED_SHADER_STAMP_MODULE}" SHADER_TARGETS_LINE
        LIMIT_COUNT 1 REGEX "^// shader-targets: ")
    string(REGEX REPLACE "^// shader-targets: " "" SHADER_TARGETS_PRESENT "${SHADER_TARGETS_LINE}")
    string(REPLACE " " ";" SHADER_TARGETS_PRESENT "${SHADER_TARGETS_PRESENT}")
    if(SPLAT_TRANSFORM_BACKEND_VULKAN AND NOT "spirv" IN_LIST SHADER_TARGETS_PRESENT)
        set(SHADER_REGENERATION_REASON "Shader modules are missing SPIR-V payloads")
    elseif(SPLAT_TRANSFORM_BACKEND_D3D12 AND NOT "dxil" IN_LIST SHADER_TARGETS_PRESENT)
        set(SHADER_REGENERATION_REASON "Shader modules are missing DXIL payloads")
    endif()
endif()

set(SHADER_GENERATION_OPTIONS "-DSHADER_OUTPUT_DIR=${SHADER_OUTPUT_DIR}")
if(SPLAT_TRANSFORM_BACKEND_D3D12)
    list(APPEND SHADER_GENERATION_OPTIONS "-DSHADER_ENABLE_DXIL=ON")
endif()
if(DEFINED DXC_EXECUTABLE AND NOT DXC_EXECUTABLE STREQUAL "")
    list(APPEND SHADER_GENERATION_OPTIONS "-DDXC_EXECUTABLE=${DXC_EXECUTABLE}")
endif()
if(SHADER_REGENERATION_REASON)
    message(STATUS "${SHADER_REGENERATION_REASON}; generating shaders")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" ${SHADER_GENERATION_OPTIONS} -P "${CMAKE_CURRENT_LIST_DIR}/compile-shaders.cmake"
        RESULT_VARIABLE SHADER_GENERATION_RESULT)
    if(NOT SHADER_GENERATION_RESULT STREQUAL "0")
        message(FATAL_ERROR "Automatic shader generation failed: ${SHADER_GENERATION_RESULT}\n${SHADER_GENERATION_HELP}")
    endif()
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${SHADER_INPUTS} ${GENERATED_SHADER_MODULES})

target_sources(splat_transform_core
    PRIVATE ${COMPUTE_SHADERS} ${SHADER_INCLUDES}
    PUBLIC FILE_SET core_generated_modules
        TYPE CXX_MODULES
        BASE_DIRS "${SHADER_INCLUDE_DIR}"
        FILES ${GENERATED_SHADER_MODULES}
)
set_source_files_properties(${COMPUTE_SHADERS} ${SHADER_INCLUDES} PROPERTIES HEADER_FILE_ONLY TRUE)
set_source_files_properties(${GENERATED_SHADER_MODULES} PROPERTIES SKIP_LINTING TRUE)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${COMPUTE_SHADERS} ${SHADER_INCLUDES})
source_group("generated\\shaders" FILES ${GENERATED_SHADER_MODULES})
