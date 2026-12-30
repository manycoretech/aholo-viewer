cmake_minimum_required(VERSION 3.31)
set(SPLAT_TRANSFORM_PACKAGE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/../../splat-transform/package.json")
file(READ "${SPLAT_TRANSFORM_PACKAGE_FILE}" SPLAT_TRANSFORM_PACKAGE_JSON)
string(JSON SPLAT_TRANSFORM_VERSION GET "${SPLAT_TRANSFORM_PACKAGE_JSON}" version)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" SPLAT_TRANSFORM_PROJECT_VERSION "${SPLAT_TRANSFORM_VERSION}")
if(NOT SPLAT_TRANSFORM_PROJECT_VERSION)
    message(FATAL_ERROR "Invalid splat-transform package version: ${SPLAT_TRANSFORM_VERSION}")
endif()
project(splat_transform VERSION "${SPLAT_TRANSFORM_PROJECT_VERSION}" LANGUAGES C CXX)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SPLAT_TRANSFORM_PACKAGE_FILE}")
configure_file(src/cli/version.h.in generated/version.h @ONLY)

include(CTest)
include(GNUInstallDirs)
option(SPLAT_TRANSFORM_STATIC_RUNTIME "Link the Linux C++ runtime statically" ON)
option(SPLAT_TRANSFORM_BACKEND_VULKAN "Enable the Vulkan compute backend" ON)
if(WIN32)
    option(SPLAT_TRANSFORM_BACKEND_D3D12 "Enable the Direct3D 12 compute backend" ON)
else()
    set(SPLAT_TRANSFORM_BACKEND_D3D12 OFF)
endif()
option(SPLAT_TRANSFORM_TEST_GPU "Run tests requiring an available GPU compute runtime" OFF)

find_package(Threads REQUIRED)
find_package(CLI11 CONFIG REQUIRED)
find_package(Eigen3 CONFIG REQUIRED)
find_package(nanoflann CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(CURL REQUIRED)
find_package(WebP CONFIG REQUIRED)
find_package(libavif CONFIG REQUIRED)
find_package(xxHash CONFIG REQUIRED)
find_package(unordered_dense CONFIG REQUIRED)
find_package(zlib-ng CONFIG REQUIRED)
if(TARGET zlib-ng::zlib-ng)
    set(_SPLAT_ZLIB_NG_TARGET zlib-ng::zlib-ng)
elseif(TARGET zlib-ng::zlibstatic)
    set(_SPLAT_ZLIB_NG_TARGET zlib-ng::zlibstatic)
elseif(TARGET zlib-ng::zlib)
    set(_SPLAT_ZLIB_NG_TARGET zlib-ng::zlib)
else()
    message(FATAL_ERROR "zlib-ng imported CMake target not found")
endif()
find_package(zstd CONFIG REQUIRED)
find_package(libzip CONFIG REQUIRED)
if(SPLAT_TRANSFORM_BACKEND_VULKAN)
    find_package(VulkanHeaders CONFIG REQUIRED)
    find_package(VulkanMemoryAllocator CONFIG REQUIRED)
endif()
if(SPLAT_TRANSFORM_BACKEND_D3D12)
    find_package(directx-headers CONFIG REQUIRED)
    if(NOT D3D12_LIB)
        unset(D3D12_LIB CACHE)
        set(_SPLAT_WIN_SDK_ARCH "x64")
        if(VCPKG_TARGET_TRIPLET MATCHES "^arm64" OR CMAKE_GENERATOR_PLATFORM MATCHES "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
            set(_SPLAT_WIN_SDK_ARCH "arm64")
        endif()
        get_filename_component(_SPLAT_WIN_KITS_ROOT
            "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]" ABSOLUTE)
        set(_SPLAT_WIN_SDK_HINTS)
        if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
            list(APPEND _SPLAT_WIN_SDK_HINTS "${_SPLAT_WIN_KITS_ROOT}/Lib/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/um/${_SPLAT_WIN_SDK_ARCH}")
        endif()
        if(CMAKE_SYSTEM_VERSION)
            list(APPEND _SPLAT_WIN_SDK_HINTS "${_SPLAT_WIN_KITS_ROOT}/Lib/${CMAKE_SYSTEM_VERSION}/um/${_SPLAT_WIN_SDK_ARCH}")
        endif()
        find_library(D3D12_LIB NAMES d3d12 HINTS ${_SPLAT_WIN_SDK_HINTS})
    endif()
    find_package(directx12-agility CONFIG REQUIRED)
    find_package(D3D12MemoryAllocator CONFIG REQUIRED)
    find_package(wil CONFIG REQUIRED)
endif()

add_library(splat_transform_core OBJECT)
set(SPLAT_TRANSFORM_SOURCE_FILES
    src/utility/logger.cpp
    src/utility/random.cpp
    src/utility/thread_pool.cpp
    src/storage/memory_budget.cpp
    src/storage/layout_planner.cpp
    src/storage/scratch_store.cpp
    src/storage/tiered_cache.cpp
    src/storage/tiered_table.cpp
    src/splat/splat.cpp
    src/splat/splat_lod.cpp
    src/splat/splat_lod_cpu.cpp
    src/splat/splat_lod_gpu.cpp
    src/splat/splat_block.cpp
    src/spatial/clustering.cpp
    src/spatial/emeans.cpp
    src/spatial/emeans_gpu.cpp
    src/spatial/kmeans.cpp
    src/spatial/cluster_gpu.cpp
    src/codec/compression.cpp
    src/codec/image.cpp
    src/io/file.cpp
    src/io/json.cpp
    src/io/file_stream.cpp
    src/io/stream_reader.cpp
    src/io/resource.cpp
    src/io/zip_archive.cpp
    src/io/ply.cpp
    src/io/spz.cpp
    src/io/format.cpp
    src/io/splat.cpp
    src/io/ksplat.cpp
    src/io/lcc.cpp
    src/io/lcc2.cpp
    src/io/sog.cpp
    src/io/esz.cpp
    src/gpu/context.cpp
    src/gpu/compute.cpp
    src/pipeline/runner.cpp
    src/pipeline/path_resolver.cpp
    src/pipeline/task.cpp
    src/pipeline/context.cpp
    src/pipeline/data_support.cpp
    src/pipeline/lod_support.cpp
    src/pipeline/tasks/read.cpp
    src/pipeline/tasks/write.cpp
    src/pipeline/tasks/modify.cpp
    src/pipeline/tasks/filter.cpp
    src/pipeline/tasks/select.cpp
    src/pipeline/tasks/replace_append.cpp
    src/pipeline/tasks/extract_lod_level.cpp
    src/pipeline/tasks/skeleton_lod.cpp
    src/pipeline/tasks/flex_lod.cpp
    src/pipeline/tasks/auto_lod.cpp
    src/pipeline/tasks/auto_chunk_lod.cpp
    src/pipeline/tasks/split.cpp
    src/pipeline/tasks/voxel.cpp
    src/pipeline/modify.cpp
    src/voxel/voxel.cpp
    src/voxel/grid.cpp
    src/voxel/voxelize.cpp
    src/voxel/backend.cpp
    src/voxel/backend_cpu.cpp
    src/voxel/backend_gpu.cpp
    src/voxel/compute.cpp
    src/voxel/gpu_workspace.cpp
    src/voxel/mesh.cpp
    src/voxel/marching_cubes.cpp
    src/voxel/coplanar_merge.cpp
)
set(SPLAT_TRANSFORM_HEADER_FILES
    include/codec/codec.h
    include/codec/compression_stream.h
    include/codec/quantization.h
    include/gpu/compute.h
    include/gpu/context.h
    include/io/esz.h
    include/io/file.h
    include/io/json.h
    include/io/ksplat.h
    include/io/lcc.h
    include/io/lcc2.h
    include/io/ply.h
    include/io/resource.h
    include/io/sog.h
    include/io/splat.h
    include/io/spz.h
    include/pipeline/context.h
    include/pipeline/path_resolver.h
    include/pipeline/runner.h
    include/pipeline/task.h
    include/pipeline/tasks/auto_chunk_lod.h
    include/pipeline/tasks/auto_lod.h
    include/pipeline/tasks/extract_lod_level.h
    include/pipeline/tasks/filter.h
    include/pipeline/tasks/flex_lod.h
    include/pipeline/tasks/modify.h
    include/pipeline/tasks/read.h
    include/pipeline/tasks/replace_append.h
    include/pipeline/tasks/select.h
    include/pipeline/tasks/skeleton_lod.h
    include/pipeline/tasks/split.h
    include/pipeline/tasks/voxel.h
    include/pipeline/tasks/write.h
    include/spatial/clustering.h
    include/spatial/features.h
    include/spatial/sh_rotation.h
    include/splat/attribute_view.h
    include/splat/splat.h
    include/splat/splat_block.h
    include/splat/splat_lod.h
    include/storage/memory_budget.h
    include/storage/schema.h
    include/storage/scratch_store.h
    include/storage/tiered_cache.h
    include/storage/tiered_table.h
    include/utility/logger.h
    include/utility/parallel.h
    include/utility/radix_sort.h
    include/utility/random.h
    include/utility/string.h
    include/utility/thread_pool.h
    include/utility/vector_hash.h
    include/voxel/voxel.h
)
set(SPLAT_TRANSFORM_PRIVATE_HEADER_FILES
    src/utility/platform_limits.h
    src/gpu/backend.h
    src/splat/splat_lod_cpu.h
    src/splat/splat_lod_gpu.h
    src/spatial/cluster_schedule.h
    src/spatial/cluster_gpu.h
    src/spatial/emeans_gpu.h
    src/io/ca_probe.h
    src/io/zip_archive.h
    src/io/file_stream.h
    src/io/stream_reader.h
    src/pipeline/data_support.h
    src/pipeline/lod_support.h
    src/voxel/grid.h
    src/voxel/brick_map.h
    src/voxel/brick_map.inl
    src/voxel/backend.h
    src/voxel/marching_tables.h
    src/voxel/voxelize.h
    src/voxel/compute.h
    src/voxel/gpu_workspace.h
)
if(SPLAT_TRANSFORM_BACKEND_VULKAN)
    list(APPEND SPLAT_TRANSFORM_SOURCE_FILES src/gpu/vulkan_context.cpp)
    list(APPEND SPLAT_TRANSFORM_PRIVATE_HEADER_FILES src/gpu/vulkan_context.h)
endif()
if(SPLAT_TRANSFORM_BACKEND_D3D12)
    list(APPEND SPLAT_TRANSFORM_SOURCE_FILES src/gpu/d3d12_context.cpp)
    list(APPEND SPLAT_TRANSFORM_PRIVATE_HEADER_FILES src/gpu/d3d12_context.h)
endif()
list(TRANSFORM SPLAT_TRANSFORM_SOURCE_FILES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
list(TRANSFORM SPLAT_TRANSFORM_HEADER_FILES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
list(TRANSFORM SPLAT_TRANSFORM_PRIVATE_HEADER_FILES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
target_sources(splat_transform_core
    PRIVATE ${SPLAT_TRANSFORM_SOURCE_FILES}
    PUBLIC FILE_SET core_headers
        TYPE HEADERS
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include"
        FILES ${SPLAT_TRANSFORM_HEADER_FILES}
    PRIVATE FILE_SET core_private_headers
        TYPE HEADERS
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src"
        FILES ${SPLAT_TRANSFORM_PRIVATE_HEADER_FILES}
)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}"
    FILES ${SPLAT_TRANSFORM_SOURCE_FILES} ${SPLAT_TRANSFORM_HEADER_FILES} ${SPLAT_TRANSFORM_PRIVATE_HEADER_FILES})

# Template implementation fragment; not a standalone header.
set_source_files_properties(src/voxel/brick_map.inl PROPERTIES
    SKIP_LINTING TRUE
)
target_link_libraries(splat_transform_core
    PUBLIC Eigen3::Eigen nlohmann_json::nlohmann_json Threads::Threads unordered_dense::unordered_dense
    PRIVATE nanoflann::nanoflann WebP::webp avif xxHash::xxhash ${_SPLAT_ZLIB_NG_TARGET} zstd::libzstd
        libzip::zip ${CMAKE_DL_LIBS} CURL::libcurl
)
# Linux Clang builds use LLVM libc++, compiler-rt builtins, and LLVM libunwind.
target_compile_options(splat_transform_core PUBLIC
    "$<$<AND:$<PLATFORM_ID:Linux>,$<CXX_COMPILER_ID:Clang>>:$<$<COMPILE_LANGUAGE:CXX>:-stdlib=libc++>>"
)
target_link_options(splat_transform_core PUBLIC
    "$<$<AND:$<PLATFORM_ID:Linux>,$<CXX_COMPILER_ID:Clang>>:-stdlib=libc++;--rtlib=compiler-rt;--unwindlib=libunwind>"
)
set_target_properties(splat_transform_core PROPERTIES
    INTERFACE_COMPILE_FEATURES cxx_std_20
    VERIFY_INTERFACE_HEADER_SETS ON
)
target_compile_definitions(splat_transform_core
    PUBLIC "$<$<PLATFORM_ID:Windows>:NOMINMAX;WIN32_LEAN_AND_MEAN;UNICODE;_UNICODE;_WIN32_WINNT=0x0A00;WINVER=0x0A00>"
)
if(SPLAT_TRANSFORM_BACKEND_VULKAN)
    target_link_libraries(splat_transform_core PRIVATE Vulkan::Headers GPUOpen::VulkanMemoryAllocator)
    target_compile_definitions(splat_transform_core
        PUBLIC SPLAT_TRANSFORM_BACKEND_VULKAN
        PRIVATE VK_NO_PROTOTYPES VMA_STATIC_VULKAN_FUNCTIONS=0 VMA_DYNAMIC_VULKAN_FUNCTIONS=1
    )
endif()
if(SPLAT_TRANSFORM_BACKEND_D3D12)
    target_link_libraries(splat_transform_core PRIVATE
        Microsoft::DirectX-Headers Microsoft::DirectX-Guids GPUOpen::D3D12MemoryAllocator WIL::WIL
    )
    target_compile_definitions(splat_transform_core PUBLIC SPLAT_TRANSFORM_BACKEND_D3D12)
endif()

add_executable(splat-transform)
target_sources(splat-transform PRIVATE
    src/cli/main.cpp
    "$<$<CXX_COMPILER_ID:MSVC>:${CMAKE_CURRENT_SOURCE_DIR}/src/cli/app.manifest>"
    PRIVATE FILE_SET cli_generated_headers
        TYPE HEADERS
        BASE_DIRS "${CMAKE_CURRENT_BINARY_DIR}/generated"
        FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h"
)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/app.manifest"
)
source_group("generated" FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/version.h")
target_link_libraries(splat-transform PRIVATE splat_transform_core CLI11::CLI11)
set_target_properties(splat-transform PROPERTIES
    LINK_OPTIONS "$<$<PLATFORM_ID:Linux>:-Wl,--exclude-libs,ALL>;$<$<AND:$<PLATFORM_ID:Linux>,$<BOOL:${SPLAT_TRANSFORM_STATIC_RUNTIME}>>:-static-libstdc++;-static-libgcc>"
)
set(SPLAT_TRANSFORM_TARGETS splat_transform_core splat-transform)

include(cmake/shaders.cmake)
if(SPLAT_TRANSFORM_BACKEND_D3D12 AND TARGET Microsoft::DirectX12-Core)
    if(CMAKE_CONFIGURATION_TYPES)
        set(_SPLAT_D3D12_STAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/D3D12")
    else()
        set(_SPLAT_D3D12_STAGE_DIR "${CMAKE_CURRENT_BINARY_DIR}/D3D12")
    endif()
    set(_SPLAT_D3D12_STAGE_COMMANDS
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_SPLAT_D3D12_STAGE_DIR}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<IF:$<CONFIG:Debug>,$<TARGET_PROPERTY:Microsoft::DirectX12-Core,IMPORTED_LOCATION_DEBUG>,$<TARGET_PROPERTY:Microsoft::DirectX12-Core,IMPORTED_LOCATION_RELEASE>>"
            "${_SPLAT_D3D12_STAGE_DIR}/D3D12Core.dll"
    )
    if(TARGET Microsoft::DirectX12-Layers)
        get_target_property(_SPLAT_D3D12_LAYERS_DLL Microsoft::DirectX12-Layers IMPORTED_LOCATION_DEBUG)
        if(NOT _SPLAT_D3D12_LAYERS_DLL)
            get_target_property(_SPLAT_D3D12_LAYERS_DLL Microsoft::DirectX12-Layers IMPORTED_LOCATION)
        endif()
        if(_SPLAT_D3D12_LAYERS_DLL AND EXISTS "${_SPLAT_D3D12_LAYERS_DLL}")
            list(APPEND _SPLAT_D3D12_STAGE_COMMANDS
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${_SPLAT_D3D12_LAYERS_DLL}"
                    "${_SPLAT_D3D12_STAGE_DIR}/d3d12SDKLayers.dll"
            )
        endif()
    endif()
    add_custom_target(splat_transform_stage_d3d12_runtime ALL ${_SPLAT_D3D12_STAGE_COMMANDS})
endif()
function(splat_transform_stage_agility_sdk TARGET_NAME)
    if(TARGET splat_transform_stage_d3d12_runtime)
        add_dependencies(${TARGET_NAME} splat_transform_stage_d3d12_runtime)
    endif()
endfunction()
splat_transform_stage_agility_sdk(splat-transform)
install(TARGETS splat-transform RUNTIME DESTINATION .)
if(SPLAT_TRANSFORM_BACKEND_D3D12 AND TARGET Microsoft::DirectX12-Core)
    install(FILES "$<TARGET_PROPERTY:Microsoft::DirectX12-Core,IMPORTED_LOCATION_RELEASE>" DESTINATION D3D12)
endif()

find_program(CLANG_FORMAT NAMES clang-format-23 clang-format-22 clang-format-21 clang-format)
if(CLANG_FORMAT)
    file(GLOB_RECURSE PROJECT_CPP_FILES CONFIGURE_DEPENDS include/*.h src/*.cpp src/*.h src/*.inl tests/*.cpp shaders/*.hlsl shaders/*.hlsli)
    add_custom_target(format COMMAND "${CLANG_FORMAT}" --style=file -i ${PROJECT_CPP_FILES} VERBATIM)
    add_custom_target(check-format COMMAND "${CLANG_FORMAT}" --style=file --dry-run --Werror ${PROJECT_CPP_FILES} VERBATIM)
endif()

if(BUILD_TESTING)
    add_executable(splat_transform_storage_tests)
    target_sources(splat_transform_storage_tests PRIVATE tests/storage_tests.cpp)
    target_link_libraries(splat_transform_storage_tests PRIVATE splat_transform_core)
    add_test(NAME storage_contracts COMMAND splat_transform_storage_tests)
    set_tests_properties(storage_contracts PROPERTIES TIMEOUT 120)
    add_executable(splat_transform_voxel_cpu_tests)
    target_sources(splat_transform_voxel_cpu_tests PRIVATE tests/voxel_cpu_tests.cpp)
    target_include_directories(splat_transform_voxel_cpu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_voxel_cpu_tests PRIVATE splat_transform_core)
    add_test(NAME voxel_cpu_contracts COMMAND splat_transform_voxel_cpu_tests)
    set_tests_properties(voxel_cpu_contracts PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "VK_DRIVER_FILES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;VK_ICD_FILENAMES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;SPLAT_TRANSFORM_D3D12_WARP=0"
        FAIL_REGULAR_EXPRESSION "Vulkan dilation failed;initialize GPU adapter"
    )
    add_executable(splat_transform_voxel_fallback_tests)
    target_sources(splat_transform_voxel_fallback_tests PRIVATE tests/voxel_fallback_tests.cpp)
    target_include_directories(splat_transform_voxel_fallback_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_voxel_fallback_tests PRIVATE splat_transform_core)
    add_test(NAME voxel_fallback_contracts COMMAND splat_transform_voxel_fallback_tests)
    set_tests_properties(voxel_fallback_contracts PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "VK_DRIVER_FILES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;VK_ICD_FILENAMES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;SPLAT_TRANSFORM_D3D12_WARP=0"
    )
    if(SPLAT_TRANSFORM_BACKEND_D3D12)
        add_test(NAME d3d12_disabled_fallback COMMAND splat_transform_voxel_fallback_tests)
        set_tests_properties(d3d12_disabled_fallback PROPERTIES
            TIMEOUT 60
            ENVIRONMENT "VK_DRIVER_FILES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;VK_ICD_FILENAMES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;SPLAT_TRANSFORM_DISABLE_D3D12=1"
        )
    endif()
    add_executable(splat_transform_streaming_tests)
    target_sources(splat_transform_streaming_tests PRIVATE tests/streaming_tests.cpp)
    target_include_directories(splat_transform_streaming_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_streaming_tests PRIVATE splat_transform_core)
    add_test(NAME streaming_contracts COMMAND splat_transform_streaming_tests)
    add_executable(splat_transform_logging_tests)
    target_sources(splat_transform_logging_tests PRIVATE tests/logging_tests.cpp)
    target_link_libraries(splat_transform_logging_tests PRIVATE splat_transform_core)
    add_test(NAME logging_contracts COMMAND splat_transform_logging_tests)
    add_executable(splat_transform_abstraction_tests)
    target_sources(splat_transform_abstraction_tests PRIVATE tests/abstraction_tests.cpp)
    target_link_libraries(splat_transform_abstraction_tests PRIVATE splat_transform_core)
    add_test(NAME abstraction_contracts COMMAND splat_transform_abstraction_tests)
    add_executable(splat_transform_geometry_tests)
    target_sources(splat_transform_geometry_tests PRIVATE tests/geometry_tests.cpp)
    target_include_directories(splat_transform_geometry_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_geometry_tests PRIVATE splat_transform_core)
    add_test(NAME geometry_contracts COMMAND splat_transform_geometry_tests)
    add_executable(splat_transform_tests)
    target_sources(splat_transform_tests PRIVATE tests/core_tests.cpp)
    target_include_directories(splat_transform_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_tests PRIVATE splat_transform_core)
    add_test(NAME core COMMAND splat_transform_tests)
    add_executable(splat_transform_sog_tests)
    target_sources(splat_transform_sog_tests PRIVATE tests/sog_tests.cpp)
    target_link_libraries(splat_transform_sog_tests PRIVATE splat_transform_core)
    add_test(NAME sog_contracts COMMAND splat_transform_sog_tests)
    set_tests_properties(sog_contracts PROPERTIES TIMEOUT 120)
    add_executable(splat_transform_pipeline_tests)
    target_sources(splat_transform_pipeline_tests PRIVATE tests/pipeline_tests.cpp)
    target_include_directories(splat_transform_pipeline_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_pipeline_tests PRIVATE splat_transform_core)
    add_test(NAME pipeline_contracts COMMAND splat_transform_pipeline_tests)
    add_executable(splat_transform_data_task_tests)
    target_sources(splat_transform_data_task_tests PRIVATE tests/data_task_tests.cpp)
    target_link_libraries(splat_transform_data_task_tests PRIVATE splat_transform_core)
    add_test(NAME data_task_contracts COMMAND splat_transform_data_task_tests)
    add_executable(splat_transform_frozen_pipeline_tests)
    target_sources(splat_transform_frozen_pipeline_tests PRIVATE tests/frozen_pipeline_tests.cpp)
    target_link_libraries(splat_transform_frozen_pipeline_tests PRIVATE splat_transform_core)
    add_test(NAME frozen_pipeline_contracts COMMAND splat_transform_frozen_pipeline_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/pipeline-v1")
    add_executable(splat_transform_threading_tests)
    target_sources(splat_transform_threading_tests PRIVATE tests/threading_tests.cpp)
    target_link_libraries(splat_transform_threading_tests PRIVATE splat_transform_core)
    add_test(NAME threading_contracts COMMAND splat_transform_threading_tests)
    add_test(NAME threading_single_worker COMMAND splat_transform_threading_tests 1)
    add_test(NAME threading_configured_workers COMMAND splat_transform_threading_tests 3)
    add_test(NAME threading_worker_limit COMMAND splat_transform_threading_tests 18446744073709551615)
    set_tests_properties(threading_contracts threading_single_worker threading_configured_workers threading_worker_limit PROPERTIES TIMEOUT 30)
    add_executable(splat_transform_shader_tests)
    target_sources(splat_transform_shader_tests PRIVATE tests/shader_tests.cpp)
    target_include_directories(splat_transform_shader_tests PRIVATE "${SHADER_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_shader_tests PRIVATE splat_transform_core)
    add_test(NAME shader_contracts COMMAND splat_transform_shader_tests)
    add_executable(splat_transform_gpu_tests)
    target_sources(splat_transform_gpu_tests PRIVATE tests/gpu_tests.cpp)
    target_include_directories(splat_transform_gpu_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(splat_transform_gpu_tests PRIVATE splat_transform_core)
    splat_transform_stage_agility_sdk(splat_transform_gpu_tests)
    add_executable(splat_transform_compute_tests)
    target_sources(splat_transform_compute_tests PRIVATE tests/compute_tests.cpp)
    target_include_directories(splat_transform_compute_tests PRIVATE "${SHADER_INCLUDE_DIR}")
    target_link_libraries(splat_transform_compute_tests PRIVATE splat_transform_core)
    splat_transform_stage_agility_sdk(splat_transform_compute_tests)
    splat_transform_stage_agility_sdk(splat_transform_geometry_tests)
    splat_transform_stage_agility_sdk(splat_transform_frozen_pipeline_tests)
    splat_transform_stage_agility_sdk(splat_transform_sog_tests)
    splat_transform_stage_agility_sdk(splat_transform_voxel_fallback_tests)
    splat_transform_stage_agility_sdk(splat_transform_pipeline_tests)
    splat_transform_stage_agility_sdk(splat_transform_data_task_tests)
    if(SPLAT_TRANSFORM_TEST_GPU)
        add_test(NAME sog_gpu_contracts COMMAND splat_transform_sog_tests --gpu)
        add_test(NAME gpu_contracts COMMAND splat_transform_gpu_tests)
        add_test(NAME compute_contracts COMMAND splat_transform_compute_tests)
    endif()
    add_test(NAME pipeline_empty COMMAND splat-transform "${CMAKE_CURRENT_SOURCE_DIR}/tests/empty.json")
    add_test(NAME pipeline_paths COMMAND "${CMAKE_COMMAND}"
        "-DCLI=$<TARGET_FILE:splat-transform>" "-DFIXTURES=$<TARGET_FILE:splat_transform_frozen_pipeline_tests>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/pipeline_paths.cmake")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND SPLAT_TRANSFORM_STATIC_RUNTIME)
        add_test(NAME linux_abi COMMAND "${CMAKE_COMMAND}" "-DEXECUTABLE=$<TARGET_FILE:splat-transform>" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_linux_abi.cmake")
    endif()
    list(APPEND SPLAT_TRANSFORM_TARGETS
        splat_transform_storage_tests
        splat_transform_voxel_cpu_tests
        splat_transform_voxel_fallback_tests
        splat_transform_streaming_tests
        splat_transform_logging_tests
        splat_transform_abstraction_tests splat_transform_geometry_tests splat_transform_tests splat_transform_sog_tests splat_transform_pipeline_tests
        splat_transform_data_task_tests
        splat_transform_frozen_pipeline_tests
        splat_transform_threading_tests splat_transform_shader_tests splat_transform_gpu_tests splat_transform_compute_tests)
endif()

set_target_properties(${SPLAT_TRANSFORM_TARGETS} PROPERTIES
    COMPILE_FEATURES cxx_std_20
    CXX_EXTENSIONS OFF
    # Native sources use C++20 without importing C++ modules.
    CXX_SCAN_FOR_MODULES OFF
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/Zc:__cplusplus;/utf-8>"
)

# Configure cross-platform SIMD baseline per target architecture.
set(_SPLAT_ARCH_HINT "")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES _SPLAT_OSX_ARCH_COUNT)
    if(_SPLAT_OSX_ARCH_COUNT EQUAL 1)
        string(TOLOWER "${CMAKE_OSX_ARCHITECTURES}" _SPLAT_ARCH_HINT)
    else()
        set(_SPLAT_ARCH_HINT "universal")
    endif()
elseif(DEFINED VCPKG_TARGET_TRIPLET AND NOT "${VCPKG_TARGET_TRIPLET}" STREQUAL "")
    string(TOLOWER "${VCPKG_TARGET_TRIPLET}" _SPLAT_ARCH_HINT)
elseif(DEFINED CMAKE_VS_PLATFORM_NAME AND NOT "${CMAKE_VS_PLATFORM_NAME}" STREQUAL "")
    string(TOLOWER "${CMAKE_VS_PLATFORM_NAME}" _SPLAT_ARCH_HINT)
elseif(DEFINED CMAKE_GENERATOR_PLATFORM AND NOT "${CMAKE_GENERATOR_PLATFORM}" STREQUAL "")
    string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _SPLAT_ARCH_HINT)
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _SPLAT_ARCH_HINT)
endif()

set(_SPLAT_TARGET_ARCH "")
if(_SPLAT_ARCH_HINT MATCHES "(^|[-_])(arm64|aarch64)($|[-_])")
    set(_SPLAT_TARGET_ARCH "arm64")
elseif(_SPLAT_ARCH_HINT MATCHES "(^|[-_])(x64|x86_64|amd64)($|[-_])")
    set(_SPLAT_TARGET_ARCH "x64")
endif()

set(_SPLAT_ARCH_COMPILE_OPTIONS "")
if(_SPLAT_TARGET_ARCH STREQUAL "arm64")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(_SPLAT_ARCH_COMPILE_OPTIONS
            "$<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-march=armv8.2-a+crc+crypto>"
        )
    endif()
elseif(_SPLAT_TARGET_ARCH STREQUAL "x64")
    if(MSVC)
        set(_SPLAT_ARCH_COMPILE_OPTIONS "/arch:AVX2")
    else()
        set(_SPLAT_ARCH_COMPILE_OPTIONS
            "$<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-march=x86-64-v3>"
        )
    endif()
endif()

if(_SPLAT_ARCH_COMPILE_OPTIONS)
    target_compile_options(splat_transform_core PUBLIC ${_SPLAT_ARCH_COMPILE_OPTIONS})
endif()
