cmake_minimum_required(VERSION 4.5)
set(SPLAT_TRANSFORM_PACKAGE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/../../splat-transform/package.json")
file(READ "${SPLAT_TRANSFORM_PACKAGE_FILE}" SPLAT_TRANSFORM_PACKAGE_JSON)
string(JSON SPLAT_TRANSFORM_VERSION GET "${SPLAT_TRANSFORM_PACKAGE_JSON}" version)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" SPLAT_TRANSFORM_PROJECT_VERSION "${SPLAT_TRANSFORM_VERSION}")
if(NOT SPLAT_TRANSFORM_PROJECT_VERSION)
    message(FATAL_ERROR "Invalid splat-transform package version: ${SPLAT_TRANSFORM_VERSION}")
endif()

# Configure Homebrew LLVM toolchain and libc++.modules.json before project() runs vcpkg and import-std probes.
if(CMAKE_HOST_APPLE)
    block()
        if(NOT CMAKE_CXX_COMPILER AND (NOT DEFINED ENV{CXX} OR "$ENV{CXX}" STREQUAL ""))
            set(_llvm_prefixes)
            find_program(_brew NAMES brew HINTS /opt/homebrew/bin /usr/local/bin NO_CACHE)
            if(_brew)
                foreach(_formula IN ITEMS llvm@23 llvm)
                    execute_process(
                        COMMAND "${_brew}" --prefix "${_formula}"
                        RESULT_VARIABLE _brew_rc
                        OUTPUT_VARIABLE _brew_llvm_prefix
                        ERROR_QUIET
                        OUTPUT_STRIP_TRAILING_WHITESPACE
                    )
                    if(_brew_rc EQUAL 0 AND NOT "${_brew_llvm_prefix}" STREQUAL "")
                        list(APPEND _llvm_prefixes "${_brew_llvm_prefix}")
                    endif()
                endforeach()
            endif()
            list(APPEND _llvm_prefixes
                "/opt/homebrew/opt/llvm@23"
                "/usr/local/opt/llvm@23"
                "/opt/homebrew/opt/llvm"
                "/usr/local/opt/llvm"
            )
            list(REMOVE_DUPLICATES _llvm_prefixes)

            set(_llvm_prefix "")
            foreach(_prefix IN LISTS _llvm_prefixes)
                if(EXISTS "${_prefix}/bin/clang++")
                    set(_llvm_prefix "${_prefix}")
                    break()
                endif()
            endforeach()

            if(_llvm_prefix)
                set(ENV{CXX} "${_llvm_prefix}/bin/clang++")
                if(NOT CMAKE_C_COMPILER AND (NOT DEFINED ENV{CC} OR "$ENV{CC}" STREQUAL "") AND EXISTS "${_llvm_prefix}/bin/clang")
                    set(ENV{CC} "${_llvm_prefix}/bin/clang")
                endif()
                if(NOT DEFINED ENV{SDKROOT} OR "$ENV{SDKROOT}" STREQUAL "")
                    find_program(_xcrun NAMES xcrun NO_CACHE)
                    if(_xcrun)
                        execute_process(
                            COMMAND "${_xcrun}" --show-sdk-path
                            RESULT_VARIABLE _sdk_rc
                            OUTPUT_VARIABLE _sdkroot
                            ERROR_QUIET
                            OUTPUT_STRIP_TRAILING_WHITESPACE
                        )
                        if(_sdk_rc EQUAL 0 AND NOT "${_sdkroot}" STREQUAL "")
                            set(ENV{SDKROOT} "${_sdkroot}")
                        endif()
                    endif()
                endif()
            endif()
        endif()

        if(NOT CMAKE_CXX_STDLIB_MODULES_JSON)
            if(DEFINED ENV{CMAKE_CXX_STDLIB_MODULES_JSON} AND NOT "$ENV{CMAKE_CXX_STDLIB_MODULES_JSON}" STREQUAL "")
                set(CMAKE_CXX_STDLIB_MODULES_JSON "$ENV{CMAKE_CXX_STDLIB_MODULES_JSON}" CACHE FILEPATH
                    "Path to libc++.modules.json for C++23 import std")
            else()
                set(_cxx_compiler "${CMAKE_CXX_COMPILER}")
                if(NOT _cxx_compiler AND DEFINED ENV{CXX} AND NOT "$ENV{CXX}" STREQUAL "")
                    set(_cxx_compiler "$ENV{CXX}")
                endif()
                if(_cxx_compiler AND NOT IS_ABSOLUTE "${_cxx_compiler}")
                    find_program(_cxx_resolved NAMES "${_cxx_compiler}" NO_CACHE)
                    if(_cxx_resolved)
                        set(_cxx_compiler "${_cxx_resolved}")
                    endif()
                endif()
                if(_cxx_compiler AND IS_ABSOLUTE "${_cxx_compiler}")
                    set(_search_dirs)
                    cmake_path(GET _cxx_compiler PARENT_PATH _cxx_bin_dir)
                    list(APPEND _search_dirs "${_cxx_bin_dir}")
                    if(EXISTS "${_cxx_compiler}")
                        file(REAL_PATH "${_cxx_compiler}" _cxx_real)
                        cmake_path(GET _cxx_real PARENT_PATH _cxx_real_dir)
                        list(APPEND _search_dirs "${_cxx_real_dir}")
                    endif()
                    list(REMOVE_DUPLICATES _search_dirs)
                    foreach(_dir IN LISTS _search_dirs)
                        foreach(_rel IN ITEMS "../lib/c++/libc++.modules.json" "../lib/libc++.modules.json")
                            cmake_path(SET _candidate NORMALIZE "${_dir}/${_rel}")
                            if(EXISTS "${_candidate}")
                                set(CMAKE_CXX_STDLIB_MODULES_JSON "${_candidate}" CACHE FILEPATH
                                    "Path to libc++.modules.json for C++23 import std")
                                break()
                            endif()
                        endforeach()
                        if(CMAKE_CXX_STDLIB_MODULES_JSON)
                            break()
                        endif()
                    endforeach()
                endif()
            endif()
        endif()
    endblock()
endif()

project(splat_transform VERSION "${SPLAT_TRANSFORM_PROJECT_VERSION}" LANGUAGES C CXX)
cmake_diagnostic(SET CMD_NON_TARGET_DIRECTIVE WARN)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SPLAT_TRANSFORM_PACKAGE_FILE}")
configure_file(src/cli/version.cppm.in generated/version.cppm @ONLY)

include(CTest)
include(GNUInstallDirs)
option(SPLAT_TRANSFORM_STATIC_RUNTIME "Link the C++ runtime statically on Linux and macOS" ON)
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
block(PROPAGATE _SPLAT_ZLIB_NG_TARGET)
    if(TARGET zlib-ng::zlib-ng)
        set(_SPLAT_ZLIB_NG_TARGET zlib-ng::zlib-ng)
    elseif(TARGET zlib-ng::zlibstatic)
        set(_SPLAT_ZLIB_NG_TARGET zlib-ng::zlibstatic)
    elseif(TARGET zlib-ng::zlib)
        set(_SPLAT_ZLIB_NG_TARGET zlib-ng::zlib)
    else()
        message(FATAL_ERROR "zlib-ng imported CMake target not found")
    endif()
endblock()
find_package(zstd CONFIG REQUIRED)
find_package(libzip CONFIG REQUIRED)
if(SPLAT_TRANSFORM_BACKEND_VULKAN)
    find_package(VulkanHeaders CONFIG REQUIRED)
    find_package(VulkanMemoryAllocator CONFIG REQUIRED)
endif()
if(SPLAT_TRANSFORM_BACKEND_D3D12)
    find_package(directx-headers CONFIG REQUIRED)
    if(NOT D3D12_LIB)
        block(PROPAGATE D3D12_LIB)
            unset(D3D12_LIB CACHE)
            set(_win_sdk_arch "x64")
            if(VCPKG_TARGET_TRIPLET MATCHES "^arm64" OR CMAKE_GENERATOR_PLATFORM MATCHES "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
                set(_win_sdk_arch "arm64")
            endif()
            cmake_host_system_information(
                RESULT _kits_root
                QUERY WINDOWS_REGISTRY "HKLM/SOFTWARE/Microsoft/Windows Kits/Installed Roots"
                VALUE "KitsRoot10"
                VIEW 64_32
                ERROR_VARIABLE _kits_err
            )
            set(_win_sdk_hints)
            if(_kits_root)
                cmake_path(CONVERT "${_kits_root}" TO_CMAKE_PATH_LIST _kits_root NORMALIZE)
                if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
                    list(APPEND _win_sdk_hints "${_kits_root}/Lib/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/um/${_win_sdk_arch}")
                endif()
                if(CMAKE_SYSTEM_VERSION)
                    list(APPEND _win_sdk_hints "${_kits_root}/Lib/${CMAKE_SYSTEM_VERSION}/um/${_win_sdk_arch}")
                endif()
            endif()
            find_library(D3D12_LIB NAMES d3d12 HINTS ${_win_sdk_hints})
        endblock()
    endif()
    find_package(directx12-agility CONFIG REQUIRED)
    find_package(D3D12MemoryAllocator CONFIG REQUIRED)
    find_package(wil CONFIG REQUIRED)
endif()

add_library(splat_transform_core STATIC)
set(SPLAT_TRANSFORM_MODULE_FILES
    src/third_party/eigen.cppm
    src/third_party/json.cppm
    src/third_party/unordered_dense.cppm
    src/utility/core.cppm
    src/utility/thread_pool.cppm
    src/utility/radix_sort.cppm
    src/utility/utility.cppm
    src/storage/schema.cppm
    src/storage/memory_budget.cppm
    src/storage/scratch_store.cppm
    src/storage/tiered_cache.cppm
    src/storage/tiered_table.cppm
    src/storage/storage.cppm
    src/gpu/backend.cppm
    src/gpu/compute.cppm
    src/gpu/gpu.cppm
    src/codec/quantization.cppm
    src/codec/image.cppm
    src/codec/compression.cppm
    src/codec/codec.cppm
    src/splat/data.cppm
    src/splat/ops.cppm
    src/splat/block.cppm
    src/splat/lod_cpu.cppm
    src/splat/lod_gpu.cppm
    src/splat/lod.cppm
    src/splat/splat.cppm
    src/spatial/core.cppm
    src/spatial/cluster_gpu.cppm
    src/spatial/emeans_gpu.cppm
    src/spatial/clustering.cppm
    src/spatial/spatial.cppm
    src/io/core.cppm
    src/io/zip_archive.cppm
    src/io/stream_reader.cppm
    src/io/resource.cppm
    src/io/ply.cppm
    src/io/spz.cppm
    src/io/splat.cppm
    src/io/ksplat.cppm
    src/io/lcc.cppm
    src/io/sog.cppm
    src/io/esz.cppm
    src/io/format.cppm
    src/io/io.cppm
    src/voxel/brick_map.cppm
    src/voxel/grid.cppm
    src/voxel/voxelize.cppm
    src/voxel/gpu_workspace.cppm
    src/voxel/backend_cpu.cppm
    src/voxel/compute.cppm
    src/voxel/marching_cubes.cppm
    src/voxel/coplanar_merge.cppm
    src/voxel/mesh.cppm
    src/voxel/writer.cppm
    src/voxel/voxel.cppm
    src/pipeline/context.cppm
    src/pipeline/modify.cppm
    src/pipeline/tasks_io.cppm
    src/pipeline/tasks_data.cppm
    src/pipeline/tasks_lod.cppm
    src/pipeline/skeleton_lod.cppm
    src/pipeline/runner.cppm
    src/pipeline/pipeline.cppm
)
if(SPLAT_TRANSFORM_BACKEND_VULKAN)
    list(APPEND SPLAT_TRANSFORM_MODULE_FILES src/gpu/vulkan_context.cppm)
endif()
if(SPLAT_TRANSFORM_BACKEND_D3D12)
    list(APPEND SPLAT_TRANSFORM_MODULE_FILES src/gpu/d3d12_context.cppm)
endif()
list(TRANSFORM SPLAT_TRANSFORM_MODULE_FILES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
target_sources(splat_transform_core
    PUBLIC FILE_SET core_modules
        TYPE CXX_MODULES
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/src"
        FILES ${SPLAT_TRANSFORM_MODULE_FILES}
)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES ${SPLAT_TRANSFORM_MODULE_FILES})

target_compile_features(splat_transform_core PUBLIC cxx_std_23)
target_link_libraries(splat_transform_core
    PUBLIC Threads::Threads
    PRIVATE Eigen3::Eigen nlohmann_json::nlohmann_json unordered_dense::unordered_dense
        nanoflann::nanoflann WebP::webp avif xxHash::xxhash ${_SPLAT_ZLIB_NG_TARGET}
        zstd::libzstd libzip::zip ${CMAKE_DL_LIBS} CURL::libcurl
)
# Share uniform compiler flags across core, CLI, and tests so CMake reuses a single std BMI.
target_compile_options(splat_transform_core PUBLIC
    "$<$<CXX_COMPILER_ID:MSVC>:/Zc:__cplusplus;/utf-8>"
    "$<$<AND:$<PLATFORM_ID:Linux>,$<CXX_COMPILER_ID:Clang>>:$<$<COMPILE_LANGUAGE:CXX>:-stdlib=libc++>>"
)
# Linux Clang builds use LLVM libc++, compiler-rt builtins, and LLVM libunwind.
target_link_options(splat_transform_core PUBLIC
    "$<$<AND:$<PLATFORM_ID:Linux>,$<CXX_COMPILER_ID:Clang>>:-stdlib=libc++;--rtlib=compiler-rt;--unwindlib=libunwind>"
)
# macOS Homebrew LLVM Clang builds embed libc++.a statically while sharing /usr/lib/libc++abi.dylib.
if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND SPLAT_TRANSFORM_STATIC_RUNTIME)
    block()
        set(_search_dirs)
        cmake_path(GET CMAKE_CXX_COMPILER PARENT_PATH _cxx_bin_dir)
        list(APPEND _search_dirs "${_cxx_bin_dir}")
        if(EXISTS "${CMAKE_CXX_COMPILER}")
            file(REAL_PATH "${CMAKE_CXX_COMPILER}" _cxx_real)
            cmake_path(GET _cxx_real PARENT_PATH _cxx_real_dir)
            list(APPEND _search_dirs "${_cxx_real_dir}")
        endif()
        list(REMOVE_DUPLICATES _search_dirs)
        set(_libcxx_archive "")
        foreach(_dir IN LISTS _search_dirs)
            foreach(_rel IN ITEMS "../lib/c++/libc++.a" "../lib/libc++.a")
                cmake_path(SET _candidate NORMALIZE "${_dir}/${_rel}")
                if(EXISTS "${_candidate}")
                    set(_libcxx_archive "${_candidate}")
                    break()
                endif()
            endforeach()
            if(_libcxx_archive)
                break()
            endif()
        endforeach()
        if(NOT _libcxx_archive)
            message(FATAL_ERROR "Static LLVM libc++.a not found relative to ${CMAKE_CXX_COMPILER}")
        endif()
        target_compile_options(splat_transform_core PUBLIC
            "$<$<COMPILE_LANGUAGE:CXX>:-D_LIBCPP_DISABLE_AVAILABILITY>"
        )
        target_link_options(splat_transform_core PUBLIC
            -nostdlib++
            "${_libcxx_archive}"
            -lc++abi
        )
    endblock()
endif()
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

# Configure cross-platform SIMD baseline per target architecture.
block()
    set(_arch_hint "")
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        list(LENGTH CMAKE_OSX_ARCHITECTURES _osx_arch_count)
        if(_osx_arch_count EQUAL 1)
            string(TOLOWER "${CMAKE_OSX_ARCHITECTURES}" _arch_hint)
        else()
            set(_arch_hint "universal")
        endif()
    elseif(DEFINED VCPKG_TARGET_TRIPLET AND NOT "${VCPKG_TARGET_TRIPLET}" STREQUAL "")
        string(TOLOWER "${VCPKG_TARGET_TRIPLET}" _arch_hint)
    elseif(DEFINED CMAKE_VS_PLATFORM_NAME AND NOT "${CMAKE_VS_PLATFORM_NAME}" STREQUAL "")
        string(TOLOWER "${CMAKE_VS_PLATFORM_NAME}" _arch_hint)
    elseif(DEFINED CMAKE_GENERATOR_PLATFORM AND NOT "${CMAKE_GENERATOR_PLATFORM}" STREQUAL "")
        string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _arch_hint)
    else()
        string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _arch_hint)
    endif()

    set(_target_arch "")
    if(_arch_hint MATCHES "(^|[-_])(arm64|aarch64)($|[-_])")
        set(_target_arch "arm64")
    elseif(_arch_hint MATCHES "(^|[-_])(x64|x86_64|amd64)($|[-_])")
        set(_target_arch "x64")
    endif()

    set(_arch_compile_options "")
    if(_target_arch STREQUAL "arm64")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set(_arch_compile_options
                "$<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>>:-march=armv8.2-a+crc+crypto>"
            )
        endif()
    elseif(_target_arch STREQUAL "x64")
        if(MSVC)
            set(_arch_compile_options "/arch:AVX2")
        else()
            set(_arch_compile_options
                "$<$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-march=x86-64-v3>"
            )
        endif()
    endif()

    if(_arch_compile_options)
        target_compile_options(splat_transform_core PUBLIC ${_arch_compile_options})
    endif()
endblock()

include(cmake/shaders.cmake)

add_executable(splat-transform)
target_sources(splat-transform
    PRIVATE
        src/cli/main.cpp
        "$<$<CXX_COMPILER_ID:MSVC>:${CMAKE_CURRENT_SOURCE_DIR}/src/cli/app.manifest>"
    PRIVATE FILE_SET cli_modules
        TYPE CXX_MODULES
        BASE_DIRS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/cli"
            "${CMAKE_CURRENT_BINARY_DIR}/generated"
        FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/cli11.cppm"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/version.cppm"
)
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" FILES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/cli11.cppm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cli/app.manifest"
)
source_group("generated" FILES "${CMAKE_CURRENT_BINARY_DIR}/generated/version.cppm")
target_link_libraries(splat-transform PRIVATE splat_transform_core CLI11::CLI11)
target_link_options(splat-transform PRIVATE
    "$<$<PLATFORM_ID:Linux>:-Wl,--exclude-libs,ALL>"
    "$<$<AND:$<PLATFORM_ID:Linux>,$<BOOL:${SPLAT_TRANSFORM_STATIC_RUNTIME}>>:-static-libstdc++;-static-libgcc>"
)

if(SPLAT_TRANSFORM_BACKEND_D3D12 AND TARGET Microsoft::DirectX12-Core)
    block()
        if(CMAKE_CONFIGURATION_TYPES)
            set(_d3d12_stage_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/D3D12")
        else()
            set(_d3d12_stage_dir "${CMAKE_CURRENT_BINARY_DIR}/D3D12")
        endif()
        set(_d3d12_stage_commands
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_d3d12_stage_dir}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<IF:$<CONFIG:Debug>,$<TARGET_PROPERTY:Microsoft::DirectX12-Core,IMPORTED_LOCATION_DEBUG>,$<TARGET_PROPERTY:Microsoft::DirectX12-Core,IMPORTED_LOCATION_RELEASE>>"
                "${_d3d12_stage_dir}/D3D12Core.dll"
        )
        if(TARGET Microsoft::DirectX12-Layers)
            get_target_property(_d3d12_layers_dll Microsoft::DirectX12-Layers IMPORTED_LOCATION_DEBUG)
            if(NOT _d3d12_layers_dll)
                get_target_property(_d3d12_layers_dll Microsoft::DirectX12-Layers IMPORTED_LOCATION)
            endif()
            if(_d3d12_layers_dll AND EXISTS "${_d3d12_layers_dll}")
                list(APPEND _d3d12_stage_commands
                    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${_d3d12_layers_dll}"
                        "${_d3d12_stage_dir}/d3d12SDKLayers.dll"
                )
            endif()
        endif()
        add_custom_target(splat_transform_stage_d3d12_runtime ALL ${_d3d12_stage_commands})
    endblock()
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
    file(GLOB_RECURSE PROJECT_CPP_FILES CONFIGURE_DEPENDS
        src/*.cppm src/cli/main.cpp tests/*.cpp shaders/*.hlsl shaders/*.hlsli)
    add_custom_target(format COMMAND "${CLANG_FORMAT}" --style=file -i ${PROJECT_CPP_FILES} VERBATIM)
    add_custom_target(check-format COMMAND "${CLANG_FORMAT}" --style=file --dry-run --Werror ${PROJECT_CPP_FILES} VERBATIM)
endif()

if(BUILD_TESTING)
    function(splat_transform_add_test_binary TARGET_NAME SOURCE_FILE)
        cmake_parse_arguments(PARSE_ARGN ARG "STAGE_AGILITY" "" "")
        add_executable(${TARGET_NAME})
        target_sources(${TARGET_NAME} PRIVATE "${SOURCE_FILE}")
        target_link_libraries(${TARGET_NAME} PRIVATE splat_transform_core)
        if(ARG_STAGE_AGILITY)
            splat_transform_stage_agility_sdk(${TARGET_NAME})
        endif()
    endfunction()

    splat_transform_add_test_binary(splat_transform_storage_tests tests/storage_tests.cpp)
    add_test(NAME storage_contracts COMMAND splat_transform_storage_tests)
    set_tests_properties(storage_contracts PROPERTIES TIMEOUT 120)

    splat_transform_add_test_binary(splat_transform_voxel_cpu_tests tests/voxel_cpu_tests.cpp)
    add_test(NAME voxel_cpu_contracts COMMAND splat_transform_voxel_cpu_tests)
    set_tests_properties(voxel_cpu_contracts PROPERTIES
        TIMEOUT 60
        ENVIRONMENT "VK_DRIVER_FILES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;VK_ICD_FILENAMES=${CMAKE_CURRENT_BINARY_DIR}/missing-vulkan-driver.json;SPLAT_TRANSFORM_D3D12_WARP=0"
        FAIL_REGULAR_EXPRESSION "Vulkan dilation failed;initialize GPU adapter"
    )

    splat_transform_add_test_binary(splat_transform_voxel_fallback_tests tests/voxel_fallback_tests.cpp STAGE_AGILITY)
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

    splat_transform_add_test_binary(splat_transform_streaming_tests tests/streaming_tests.cpp)
    add_test(NAME streaming_contracts COMMAND splat_transform_streaming_tests)

    splat_transform_add_test_binary(splat_transform_logging_tests tests/logging_tests.cpp)
    add_test(NAME logging_contracts COMMAND splat_transform_logging_tests)

    splat_transform_add_test_binary(splat_transform_abstraction_tests tests/abstraction_tests.cpp)
    add_test(NAME abstraction_contracts COMMAND splat_transform_abstraction_tests)

    splat_transform_add_test_binary(splat_transform_geometry_tests tests/geometry_tests.cpp STAGE_AGILITY)
    add_test(NAME geometry_contracts COMMAND splat_transform_geometry_tests)

    splat_transform_add_test_binary(splat_transform_tests tests/core_tests.cpp)
    add_test(NAME core COMMAND splat_transform_tests)

    splat_transform_add_test_binary(splat_transform_sog_tests tests/sog_tests.cpp STAGE_AGILITY)
    add_test(NAME sog_contracts COMMAND splat_transform_sog_tests)
    set_tests_properties(sog_contracts PROPERTIES TIMEOUT 120)

    splat_transform_add_test_binary(splat_transform_pipeline_tests tests/pipeline_tests.cpp STAGE_AGILITY)
    add_test(NAME pipeline_contracts COMMAND splat_transform_pipeline_tests)

    splat_transform_add_test_binary(splat_transform_data_task_tests tests/data_task_tests.cpp STAGE_AGILITY)
    add_test(NAME data_task_contracts COMMAND splat_transform_data_task_tests)

    splat_transform_add_test_binary(splat_transform_frozen_pipeline_tests tests/frozen_pipeline_tests.cpp STAGE_AGILITY)
    add_test(NAME frozen_pipeline_contracts COMMAND splat_transform_frozen_pipeline_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/pipeline-v1")

    splat_transform_add_test_binary(splat_transform_threading_tests tests/threading_tests.cpp)
    add_test(NAME threading_contracts COMMAND splat_transform_threading_tests)
    add_test(NAME threading_single_worker COMMAND splat_transform_threading_tests 1)
    add_test(NAME threading_configured_workers COMMAND splat_transform_threading_tests 3)
    add_test(NAME threading_worker_limit COMMAND splat_transform_threading_tests 18446744073709551615)
    set_tests_properties(threading_contracts threading_single_worker threading_configured_workers threading_worker_limit PROPERTIES TIMEOUT 30)

    splat_transform_add_test_binary(splat_transform_shader_tests tests/shader_tests.cpp)
    add_test(NAME shader_contracts COMMAND splat_transform_shader_tests)

    splat_transform_add_test_binary(splat_transform_gpu_tests tests/gpu_tests.cpp STAGE_AGILITY)
    splat_transform_add_test_binary(splat_transform_compute_tests tests/compute_tests.cpp STAGE_AGILITY)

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
        add_test(NAME linux_abi COMMAND "${CMAKE_COMMAND}"
            "-DEXECUTABLE=$<TARGET_FILE:splat-transform>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_linux_abi.cmake")
    endif()
    if(APPLE AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND SPLAT_TRANSFORM_STATIC_RUNTIME)
        add_test(NAME darwin_abi COMMAND "${CMAKE_COMMAND}"
            "-DEXECUTABLE=$<TARGET_FILE:splat-transform>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_darwin_abi.cmake")
    endif()
endif()
