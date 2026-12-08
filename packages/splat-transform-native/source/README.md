# Native splat-transform

Standalone C++20 processing engine for V2 JSON pipelines. The executable accepts a pipeline filename or `-` for stdin. `--help` prints usage information and exits. `--version` prints the full package version, including prerelease suffixes, and exits. `--list-gpu` lists available GPU compute adapters as JSON and exits before pipeline execution. Node is only needed for the npm CLI and JavaScript subprocess wrapper.

V2 task paths default to the directory containing the pipeline file (`pipelineDir`). Set `"base": "workDir"` to use the process working directory. The `${pipelineDir}` and `${workDir}` placeholders in task paths are supported only in V2. When reading from stdin, both refer to the working directory. To migrate a V1 file, set `"version": 2` and `"base": "workDir"` to preserve existing path targets, or express relative paths from the config directory and omit `base`.

CLI11 generates help and validates command-line arguments. `-h` is an alias for `--help`. A pipeline input and `--list-gpu` are mutually exclusive; unknown options and invalid argument combinations print a diagnostic and help to stderr with exit code 2. Help and version requests exit with code 0, and pipeline/I/O failures use code 1. Use `--` before a filename that starts with `-`. Paths are treated as UTF-8, including on Windows; slash-prefixed Windows option syntax is disabled so paths starting with `/` remain positional arguments. CLI11 is supplied by vcpkg and linked only to the standalone executable.

## Build

Install CMake 3.31+, a C++20 compiler, and vcpkg. Set `VCPKG_ROOT` to the bootstrapped vcpkg checkout. Linux CI uses Ubuntu 22.04 and Clang 21 through `/usr/bin/cc` and `/usr/bin/c++`. Linux Clang builds also require the matching compiler-rt development package. Windows builds target Windows 10 or later (`_WIN32_WINNT=0x0A00`, `WINVER=0x0A00`). Windows presets let CMake select the generator and host architecture; use the preset matching the native build host, or pass cross-compilation settings explicitly. AppleClang builds enable `-fexperimental-library` for the logger translation unit because libc++ currently gates `<syncstream>` behind that flag.

CMake automatically generates missing or outdated shader headers during configuration. Install DXC using the [development setup](#dxc-and-shader-generation) below, or download matching CI shader headers to build without DXC. Run from this directory:

```sh
cmake --workflow --preset x64-windows-static
cmake --workflow --preset arm64-windows-static
cmake --workflow --preset x64-linux
cmake --workflow --preset arm64-linux
cmake --workflow --preset arm64-osx
```

Choose the preset for the current platform. Each workflow configures, builds, installs, and runs CPU tests. Installation writes the executable into the corresponding sibling platform package. License files are added during package publishing. npm build scripts invoke CMake directly.

CI clones the vcpkg default branch with full history and runs its bootstrap script. Windows and macOS use a separate checkout at `${RUNNER_TEMP}/aholo-vcpkg`; the Linux build image uses `/opt/vcpkg`. Local builds should also use a full clone and set `VCPKG_ROOT` to that bootstrapped checkout.

The baseline in `vcpkg-configuration.json` selects dependency versions independently of the vcpkg checkout's HEAD. CI does not check out that commit. The Linux image includes the registry configuration in its cache key and passes its hash as `VCPKG_CACHE_KEY` to refresh the clone layer when the configuration changes. Cached images otherwise retain the vcpkg revision from their last build; use the `force-build-image` workflow input to refresh the entire image.

Linux presets explicitly use `/usr/bin/ninja`; macOS uses `/opt/homebrew/bin/ninja`, `/opt/homebrew/bin/nasm`, and the system C/C++ compilers.

After updating the baseline or changing the vcpkg checkout, configure with `cmake --fresh --preset x64-windows-static` (or the matching platform preset) before building. This clears cached dependency paths, including library names that can change between port versions.

The Linux CI image also retains Node.js 24 through fnm for the separate regression test suite. `NODE_VERSION` remains a build argument and participates in the image cache key. The native CMake build itself does not require Node.js.

Presets use build/ by default. Workflow mode takes the binary directory from its configure preset and does not accept a -B override. When Windows and WSLC share a source checkout, use a separate Linux directory through the configure command, then build and test that directory:

```sh
cmake --preset x64-linux -B build/x64-linux
cmake --build build/x64-linux --target install --parallel 8
ctest --test-dir build/x64-linux --output-on-failure
```

Run these commands inside the Ubuntu 22.04 build container. The preset still supplies the toolchain and installation destination. Normal CI jobs have separate workspaces and can use the workflow commands directly.

The main packages/splat-transform/package.json is the version source. CMake uses its numeric part for the project version and reconfigures when the manifest changes. configure_file generates build-directory generated/version.h from src/cli/version.h.in with the full version for native --version output. The npm CLI and publishing script also use the full version, including prerelease suffixes. Platform package manifests keep version 0.0.0 in source control; scripts/publish-packages.mjs assigns the main package version to them and the matching optional dependencies before publishing. Changing the main package manifest also triggers the native build workflow.

Vcpkg supplies static image/compression/archive/HTTP libraries, Eigen, nanoflann, nlohmann-json, Vulkan headers, VMA, and on Windows DirectX-Headers, DirectX 12 Agility SDK (`D3D12Core.dll`), D3D12MemoryAllocator, and WIL. DXC is a separate development tool used only to generate shader headers. The native CMake build reuses matching headers without finding DXC and invokes the generator only when headers need regeneration. Vcpkg does not install or build DXC.

### DXC and shader generation

Shader generation requires CMake 3.31+ and a DXC build with SPIR-V support for the development host. CI uses Microsoft's [DXC v1.9.2609 release](https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.9.2609); use that version where available to match CI.

| Platform                    | DXC setup                                                                                                                                                                                                                                                           |
| --------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Windows x64 / ARM64         | Extract `dxc_2026_09_29.zip` from the release. Add the matching `bin/x64` or `bin/arm64` directory to `PATH`, keeping the DLLs beside `dxc.exe`.                                                                                                                    |
| Linux x64                   | Extract `linux_dxc_2026_09_28.x86_x64.tar.gz` from the release. Add its `bin` directory to `PATH` and preserve the adjacent `lib` directory.                                                                                                                        |
| macOS                       | Install the [LunarG Vulkan SDK](https://vulkan.lunarg.com/doc/view/latest/mac/getting_started.html), then source its `setup-env.sh` or use `$VULKAN_SDK/bin/dxc` explicitly. The SDK includes a SPIR-V-enabled DXC; its version may differ from CI.                 |
| Linux ARM64 / source builds | Use a native DXC with SPIR-V support, or follow the [upstream Unix build instructions](https://github.com/microsoft/DirectXShaderCompiler/blob/main/docs/BuildingAndTestingDXC.rst) with `ENABLE_SPIRV_CODEGEN=ON`. The pinned release's Linux archive is x64-only. |

Check `dxc --version` and verify that it can compile with `-spirv`. A DXC bundled with another toolchain may omit the SPIR-V backend even when its help lists `-spirv`. Compilation, input hashing, variant enumeration, and header generation run directly through CMake; no Python or Node.js installation is needed.

Normal CMake configure and workflow commands generate the headers automatically when needed. Changes to `shaders/*.hlsl`, `shaders/*.hlsli`, `cmake/compile-shaders.cmake`, or `cmake/shader-inputs.cmake` also trigger reconfiguration and regeneration on the next build. To generate headers explicitly, run from this directory:

```sh
cmake -P cmake/compile-shaders.cmake
# Optional explicit compiler path; -D arguments must precede -P:
cmake -DDXC_EXECUTABLE=/path/to/dxc -P cmake/compile-shaders.cmake
# Generate for a different native build directory:
cmake -DSHADER_OUTPUT_DIR=build/arm64/generated/shaders -P cmake/compile-shaders.cmake
```

This CMake script runs independently of the native project: it does not configure C++, install vcpkg dependencies, or require a CMake build directory.

The CMake script also accepts `DXC_EXECUTABLE` as an environment variable and otherwise searches `PATH`. It resolves shader sources relative to the script, so it can be invoked from any working directory. Native configuration also accepts `-DDXC_EXECUTABLE=/path/to/dxc`; workflow presets can use `DXC_EXECUTABLE` from the environment.

Native builds write headers to `${CMAKE_CURRENT_BINARY_DIR}/generated/shaders`, so separate `cmake -B` directories have separate outputs. Standalone generation defaults to `source/build/generated/shaders`, matching the supplied presets. Override the output with `-DSHADER_OUTPUT_DIR=/path/to/generated/shaders` in either native configuration or the standalone CMake command; the path must end in a `shaders` directory so C++ sources include generated headers as `<shaders/...>`. Relative output paths are resolved against the native binary directory during configuration, or against the working directory for standalone commands.

The generator compiles every `shaders/*.hlsl` entry point and the 32 clustering variants into multi-backend `gpu::ShaderCode` headers plus the aggregate `cluster.h` in the selected output directory. On Windows (including CI), it emits both SPIR-V and signed DXIL payloads (with precompiled DXIL variants for shaders using specialization constants); non-Windows builds strip DXIL blocks at preprocess time via `SPLAT_TRANSFORM_BACKEND_D3D12`. The source `shaders/` directory contains only HLSL inputs. Outputs under `build/` are covered by the existing Git ignore rule. Temporary files are staged inside the output directory and removed after generation; existing headers are replaced only after every shader compiles successfully. Unchanged headers retain their timestamps. Missing headers, missing target payloads, or an input checksum mismatch trigger automatic regeneration. If DXC is unavailable or compilation fails, configuration stops with a diagnostic and the previous headers remain intact.

CI runs `cmake -P packages/splat-transform-native/source/cmake/compile-shaders.cmake` once on Windows with the pinned, SHA-512-verified DXC archive (including `dxil.dll` for DXIL signing). It uploads `source/build/generated/shaders/*.h` as the `native-shader-headers` artifact. Every Windows, Linux, and macOS native build job downloads it into `source/build/generated/shaders/`, matching the presets' binary directory. Matching artifacts skip generation and do not require DXC on those hosts. A developer can also extract the artifact from a successful workflow for the same source revision into their build directory's `generated/shaders/` folder. Subsequent shader changes require a local DXC for automatic regeneration or an updated matching artifact.

Shaders target Vulkan 1.2 / SPIR-V 1.5 and Direct3D 12 Shader Model 6.0 / DXIL through `shaders/abi.hlsli`, using explicit descriptor bindings, push/root constants, and std430/cbuffer-compatible 32-bit scalar layouts. The build uses `-fvk-use-gl-layout` for SPIR-V and does not require scalar-block-layout or subgroup extensions. Lloyd shader variants cover SH1 through SH4 and select a tile within the device's shared-memory limit (skipping DXIL for variants above D3D12's 32 KiB group-shared limit). The e-means assignment shader specializes its column count for each SH degree and uses 12,544 bytes of workgroup memory. Linear kernels receive the dispatch width through push/root constants to preserve indexing across two-dimensional dispatches.

splat_transform_core is an OBJECT library shared by the executable and native tests. target_sources and header FILE_SETs declare its sources, public headers, private headers, and generated shader headers; source_group mirrors their directories in Visual Studio. VERIFY_INTERFACE_HEADER_SETS is enabled on splat_transform_core so `cmake --build build --target all_verify_interface_header_sets` verifies every public header compiles standalone. Its object files, usage requirements, and link dependencies are consumed directly by those targets. Installation places the executable (and `D3D12/D3D12Core.dll` on Windows) into the corresponding sibling platform package.

Windows builds compile both Direct3D 12 (via the DirectX 12 Agility SDK and D3D12MemoryAllocator) and Vulkan backends, prioritizing D3D12 adapters before Vulkan adapters during enumeration. D3D12 compute requires `ID3D12Device10`, Shader Model 6.0, and Enhanced Barriers (`D3D12_FEATURE_D3D12_OPTIONS12::EnhancedBarriersSupported`); adapters without Enhanced Barriers support are skipped during enumeration so older drivers still fall back to Vulkan. Software D3D12 adapters (WARP) are excluded by default so headless machines still take the native CPU fallback; setting `SPLAT_TRANSFORM_D3D12_WARP=1` appends the Windows WARP adapter after hardware D3D12 adapters for headless CI or opt-in testing. Per-backend enumeration failures are isolated so a missing or broken Vulkan loader still exposes D3D12 devices cleanly. Vulkan-Hpp loads the user-provided Vulkan loader when Vulkan is enumerated or selected. Vulkan compute requires a Vulkan 1.2+ loader and compute-capable device with the `timelineSemaphore` feature available. macOS requires a MoltenVK installation supporting Vulkan 1.2 or newer. No Vulkan loader, driver, Dawn module, or D3D compiler is shipped. CPU tasks run without initializing any GPU backend. Windows uses the static MSVC runtime. Linux Clang builds use LLVM compiler-rt builtins with GCC's unwinder; the build image includes `libclang-rt-21-dev` so libyuv's ARM64 SME kernels resolve their runtime helpers. When built with Clang, the Linux executable links compiler-rt, libstdc++, and the unwinder statically while retaining the Ubuntu 22.04 glibc baseline.

## Compute HAL and backends

`include/gpu/compute.h` defines the compute HAL. Task code uses `ComputeDevice`, `Buffer`, `ComputePipeline`, `DescriptorTable`, `CommandList`, `Queue`, `Fence`, and `pipeline_hash()` without including native graphics headers or interpreting shader bytecode formats. `src/gpu/compute.cpp` validates cross-backend contracts and forwards resource and command operations to the active backend. Resource objects own their implementations and native resources through `unique_ptr`; bindings and submission records borrow pointers without extending lifetimes. Pipeline caching belongs to task code.

`src/gpu/backend.h` defines the adapter contracts. `src/gpu/d3d12_context.h`/`.cpp` (Windows only) implement them with Direct3D 12 Agility SDK and D3D12MemoryAllocator; `src/gpu/vulkan_context.h`/`.cpp` implement them with Vulkan-Hpp and VMA. Each adapter owns native resource creation, descriptor/root binding, barriers, queue synchronization, and completion waits. `src/gpu/context.cpp` owns one lazily initialized context through `unique_ptr`; the top-level `DeviceGuard` releases it when the pipeline ends. Clustering data packing, memory-budget scheduling, and streaming slots live in `src/spatial/cluster_gpu.cpp`; candidate generation, voxel dispatch splitting, and dilation passes live in `src/voxel/compute.cpp`.

SOG clustering caps GPU batches at the existing CPU reduction partition size, rounded to a workgroup boundary. Ordered label readbacks release completed partitions to the shared CPU pool while later batches remain on the GPU. The caller owns the output labels and joins CPU consumers before updating centroids or unwinding. Row accumulation and partition merge order are preserved. The `kmeans assign` timer includes this overlap; `kmeans update tail` measures only the remaining CPU work and centroid merge after assignment.

Large Lloyd clustering sessions with resident input compare three existing shared-memory tile variants using the first real centroids. The sample is bounded by 131,072 points, one thirty-second of the input, and the resident batch size. Each candidate warms up on at most 16,384 of the sampled points. Two full-size timing passes then run in alternating order. A different tile is selected only when its best sample is more than 5% faster than the original capacity-based choice. Selection runs once per session, stays within device limits, and is included in the first assignment's elapsed time. Small jobs and sessions without cached input retain the original choice. Voxel candidate bins are sorted independently through a bounded number of shared-pool jobs, preserving ascending candidate order within each bin.

`DeviceInfo` reports the global `index`, `name`, numeric `ApiType api`, raw `uint32_t api_version`, vendor/device IDs, and UUID. `ApiType::Vulkan = 0` and `ApiType::D3D12 = 1` match the JavaScript enum. The version comes directly from the device's API version (`apiVersion` on Vulkan, `D3D_FEATURE_LEVEL` on D3D12). The JavaScript CLI handles API names and version decoding. `DeviceRegistry` appends each backend's enumeration in order (D3D12 before Vulkan on Windows), isolates per-backend enumeration errors, assigns contiguous indices across all APIs, and maps selection back to the owning factory and backend-local index. When at least one adapter is available, an out-of-range device index logs a warning and falls back to GPU `0`; when no adapters are available, initialization fails with per-backend diagnostics. The same hardware exposed by multiple APIs remains separate entries. Indices belong to the current enumeration and are not persistent hardware identifiers.

Record bindings separately from dispatch:

```cpp
auto& queue = device.default_queue();
auto fence = device.create_fence();
const std::array<gpu::BufferRange, 2> bindings { gpu::BufferRange { &input }, { &output } };
auto table = device.create_descriptor_table(pipeline, bindings);
auto commands = device.create_commands();
commands.begin();
commands.copy(upload, input, input_bytes);
commands.bind_pipeline(pipeline);
commands.bind_descriptor_table(table);
commands.push_constants(std::as_bytes(std::span(&parameters, 1)));
commands.dispatch({ groups_x, groups_y, 1 });
commands.copy(output, readback, output_bytes);
commands.end();
const auto completion_value = queue.submit(commands, fence);
queue.wait_cpu(fence, completion_value);
readback.read_into(result_bytes);
// fence.completed_value() polls progress without blocking.
commands.reset(); // discard the recording before the next begin()
```

- `BufferMemory::Device`, `Upload`, and `Readback` distinguish storage resources and the two transfer directions. Storage bindings declare `BufferAccess::Read` or `ReadWrite`. `fill()` requires four-byte-aligned ranges; storage offsets follow the selected device's alignment limit.
- `ComputeDevice::create_descriptor_table(pipeline, buffers)` creates immutable bindings for descriptor table 0. Supply one in-bounds, aligned device storage buffer range from the same device for each slot in `ComputeShader::bindings`. Overlapping ranges of one buffer cannot mix `Read` and `ReadWrite` in the same table; disjoint subranges are allowed. A table can be bound to any pipeline with the same ordered access layout. Updating buffer contents preserves the table. Changing a bound buffer or range requires a new table.
- `Buffer`, `ComputePipeline`, `DescriptorTable`, `CommandList`, and `Fence` are move-only owners of their native resources. `ComputeDevice` is a copyable raw-pointer view of the current context; it has no owning implementation or reference count. The context owns its default queue, and `default_queue()` returns a borrowed reference. All views and resources borrow the context, whose lifetime is controlled by the top-level `DeviceGuard`.
- Declare `DeviceGuard` before GPU tasks and resources so they are destroyed first. Finish submissions and destroy resources before the guard exits or `select_device()` changes the device index. Changing the index releases the current context; the next `ComputeDevice` lazily initializes the selected device. There is no per-view lifetime extension or nested-context restoration.
- Descriptor tables borrow their buffers, and command lists borrow every resource used by their recording. The Vulkan adapter allocates and writes a descriptor set in the table factory, and the table owns its descriptor pool. `CommandList::bind_descriptor_table()` only records a bind. Table lifetime is independent of command pool resets, so multiple recordings can borrow the same caller-owned table.
- The caller must keep submitted command lists, fences, buffers, pipelines, and descriptor tables alive until completion is observed through `wait_cpu()` or `completed_value()`. Keep resources alive for any later replay as well. Reset the recording before reuse if a recorded resource has been released. Task owners must also finish pending work before releasing resources during exception unwinding.
- `Queue::submit(commands, fence)` allocates and returns that fence's next completion value. Store the returned value with the submitted work and pass it to `wait_cpu`; callers do not allocate or increment signal values. One fence can track multiple in-flight submissions. Each recording can have only one pending submission.
- `ComputeDevice::create_fence(initial_value = 0)` creates a 64-bit completion timeline. Each successful submission advances its counter by one. Use a new fence for further submissions once the counter reaches `std::numeric_limits<uint64_t>::max()`. Moving a fence transfers its timeline and counter. Each fence has one signaling queue. `Fence::completed_value()` reads the backend timeline.
- `Queue::wait_cpu(fence, value)` waits for the timeline to reach `value`. Pass the initial value or a value returned by a submission. Waiting on a later submission also covers earlier work on the same queue. `Queue::wait_cpu()` waits for all queued work.
- The Vulkan adapter implements fences with timeline semaphores, signals values through `VkTimelineSemaphoreSubmitInfo`, polls with `vkGetSemaphoreCounterValue`, and waits with `vkWaitSemaphores` through the Vulkan 1.2 core interfaces. The D3D12 adapter implements fences with `ID3D12Fence` and Win32 wait events, binds storage buffers via Root SRV/UAV descriptors, fills device buffers via a built-in compute kernel, allocates buffers with `D3D12MA::Allocator::CreateResource3` (`D3D12_BARRIER_LAYOUT_UNDEFINED`), and synchronizes via Enhanced Barriers (`ID3D12GraphicsCommandList7::Barrier` global memory barriers) so closed recordings stay replayable without per-resource state tracking. The HAL supplies internally allocated signal values to the adapter.
- `CommandList::begin()` only starts a new or explicitly reset recording. `CommandList::reset()` discards the previous commands and borrowed binding state; it also allows abandoning an unfinished recording. Caller-owned resources and tables remain valid. It never submits or waits. Observe a submitted list's completion through a queue CPU wait or fence polling before resetting it. Replaying an ended recording requires no command reset. The Vulkan adapter resets the recording's private command pool while keeping its pool and command buffer allocated.
- After `bind_pipeline()`, bind a compatible table and the complete push constant block before dispatch. Pipelines with no buffer slots need no table. Repeated dispatches can reuse bindings or replace constants independently. Zero-sized dispatches execute no work.
- Host writes through `mapped_data()` or `upload()`, and reads through `read_into()`, require completion of submissions using that buffer. `upload()` and `read_into()` copy up to the available buffer bytes. `mapped_data()` is for upload buffers and requires `flush()` after writes. Device selection and GPU API calls use a single host thread, which can queue multiple GPU submissions.

`src/voxel/gpu_workspace.h` provides the voxel task's private synchronous pass executor, buffer reuse policy, and pipeline cache. Cache keys are hashed with `gpu::pipeline_hash()` over shader asset identity/payloads, entry point, binding access, push constant size, and specialization constants; shader names are diagnostic labels. The workspace creates and owns descriptor tables for each chain's current buffer ranges through completion, and releases its buffers and cached pipelines when the task ends. Clustering records `CommandList` directly to retain its streaming schedule and shares one completion timeline across centroid uploads and batch slots, with each slot retaining its own completion value. Each cached or streaming clustering slot owns one descriptor table created during allocation and reuses it across all iterations. Streaming command resets and tail-batch push constant changes do not allocate or rewrite descriptors; centroid uploads update buffer contents without replacing bindings. Both task implementations finish pending work while their owned resources are still alive on exception paths.

Generated shaders are opaque `gpu::ShaderCode` assets under `splat_transform::shaders`. Tasks pass assets to the HAL without interpreting compiled bytes. Each backend picks its matching payload (`ShaderFormat::Spirv` on Vulkan, `ShaderFormat::Dxil` and precompiled specialization variants on D3D12); task algorithms and command recording continue to use the same HAL.

Configure with `-DSPLAT_TRANSFORM_TEST_GPU=ON` to register `sog_gpu_contracts`, `gpu_contracts`, and `compute_contracts`. The HAL tests exercise buffer transfers, resource lifetimes, command reset and replay, descriptor reuse, independent same-name shaders, 64-bit fence values, waits, polling, and context recreation. GPU task tests also cover device-selection failure and recovery after releasing old resources. `splat_transform_gpu_tests --large` additionally exercises large candidate grids, dispatch splitting, density accumulation, and dilation boundaries.

## Numerical precision

Gaussian attributes and migrated pipeline, codec, SH rotation, clustering, and voxel arithmetic use float. Gaussian rotations use Eigen::Quaternionf and Eigen normalization. The LOD GaussianCache and its covariance, density, sampling, and edge-cost calculations retain double precision.

PLY float64 fields are read at their declared width before conversion. JSON point indices are read as uint32 values and RGBA channels as floats. Packed fields and counts retain integer storage. Quantization uses normalized values and float prefix sums. Compare outputs after decoding with the format's numerical tolerances.

utility::default_random() lazily initializes a thread-local std::mt19937 using std::random_device. Each thread seeds its engine once, then reuses it without shared state or locking. SOG centroid initialization and empty-cluster replacement use this entrypoint, so successive exports can produce different clustering results. LOD retains its existing fixed-seed Gaussian sampling and double precision.

## SOG scheduling and memory

SOG reads v1/v2/v3 and writes v2 by default. `Write.version: 3` enables v3 exp-map rotations in the RGB channels of a separate `quats.webp` texture, square-root opacity up to 1.5625, and 24-bit SH labels. SOG v3, PLY and SPZ v4 support SH4. SOG v2, SPZ v3, USPZ and ESZ encode up to SH3. SOG omits optional blind data and metadata. `FileOptions` shares `version` and `compress_level` across formats: unsupported versions select SOG v2 or SPZ v3, and compression level remains SPZ-only.

`palette_size` (`Write.paletteSize`) defaults to `0`. The writer trains visibility-weighted mini-batch e-means and selects a palette against `color_error` (`Write.colorError`), the view-averaged per-channel RMS colour error in 8-bit levels before codebook quantization. Missing or invalid targets use `5`. If the target is out of reach the writer uses the version limit. A positive `palette_size` selects fixed-size Lloyd clustering, clamped to the input count and to 65536 entries for v2 or 262144 for v3. The writer compares the resident device buffers with the GPU backend's available device-local memory budget before starting the search. If the budget or an allocation is insufficient, it uses a power-of-two Lloyd palette of up to 65536 entries.

E-means packs shuffled SH features and weights with the shared CPU pool, overlaps initial staging uploads when budget permits, and keeps features, weights, and labels resident in per-chunk GPU buffers. Chunk sizes respect the storage binding and dispatch limits. Chunk storage is independent of assignment submission size, while each chunk's binning and reduction stay fused with its final assignment slice. The uncalibrated cold-start row target is bounded by one chunk's row count (up to 65,536) and 2^34 padded SH terms, aligned to one 128-row workgroup. Completed GPU intervals estimate and smoothly track SH throughput across the entire palette search, targeting approximately 48 ms per submission within a four-chunk (up to 262,144 rows) ceiling without a static SH-term cap so faster GPUs scale freely on large SOG v3 palettes while avoiding compositor preemption demotion. Up to two command buffers are in flight. Two fast packets under 36 ms grow the row budget proportionally toward 48 ms (at most doubling the submitted slice), two consecutive waits of at least 250 ms scale it down toward 48 ms, and a blocking wait of at least 1 s cuts the observed budget to at most one quarter. Reductions and centroid updates preserve the original training batch boundaries. The device budget includes padded features, weights, labels, centroid tables, and reduction buffers. Upload and readback allocations are checked against their selected memory heap. Its GPU nearest-centroid shader loads a tile of 64 centroids into workgroup memory. Each lane scores two points against that tile using FP32 dot products and keeps the nearest label for each point. The GPU groups points by label and accumulates weighted sums across the whole training batch before updating centroids, squared norms and closing-epoch means. Every five batches the host reads cluster usage and selects donor/child pairs for a GPU split. Each palette trial reads back the centroids and streams chunk labels through the bounded host readback buffer. The CPU pool evaluates weighted SH distances in bounded blocks. The host sums them in point order and reuses the per-centroid errors when growing the palette.

Lloyd overlaps initial cached-point uploads, uploads centroids once per iteration, and reuses cached per-slice recordings. The existing shader tile benchmark also predicts the duration of a full batch. A projected duration of at least 500 ms limits subsequent submissions to approximately 250 ms of work while keeping disjoint cached slices pipelined across two in-flight submissions. Two consecutive slow GPU completions of at least 500 ms or one blocking wait of at least 1 s reduce the limit during assignment with bounded per-step backoff. Faster batches keep their single-recording batch size. Points that fit the budget stay on the device. Other points alternate through at most two reusable streaming slots, with batch sizes constrained by memory, storage-buffer capacity, and workgroup limits.

The caller coordinates GPU clustering while independent texture preparation and WebP encoding jobs use the process-wide default CPU pool. SOG members are already compressed WebP images, so the outer ZIP uses STORE. Member generation runs in parallel; libzip assembles the final archive sequentially.

Lloyd uses the reported available device-local heap budget to cache as much input as fits. On Vulkan, `VK_EXT_memory_budget` supplies the budget when available and VMA estimates it from the heap and its own allocations otherwise; on Direct3D 12, D3D12MA queries DXGI adapter memory budgets. Allocation failures retry with a smaller budget down to 32 MiB. Host staging, driver allocations, and other GPU operations also contribute to peak memory.

Memory scheduling is automatic and preserves the existing pipeline JSON parameters. Pipeline JSON on stdin remains supported:

```powershell
Get-Content -Raw pipeline.json | ./splat-transform.exe -
```

## CPU task scheduling and compression

threading::default_pool() creates one process-wide pool on first access. LOD generation, cluster-center updates, bundle writers, SOG texture jobs, CPU voxel jobs, and parallel gzip blocks all reuse it. Optional top-level pipeline `cpuWorkers` configures the count before any task runs. It must be a positive integer; larger values are capped at `max(1, std::thread::hardware_concurrency() - 1)`. This uses logical hardware threads and falls back to one worker when hardware concurrency is zero or one. Omitting the field preserves the existing policy: half the next power of two of hardware concurrency, clamped to 1–16. Explicit configuration logs the effective count. Bundle writers limit in-flight file writes to the pool's worker count.

threading::configure_default_pool() runs on the pipeline thread before any CPU work starts. threading::default_pool() retains its function-local static instance and lazy initialization. threading::default_thread_count() returns the configured count, including for compression scheduling and the separate zstd pool's initialization. Each npm CLI or JavaScript run starts a new native process, so separate pipelines can use different counts.

Workers use std::jthread and stop-token-aware condition-variable waits. Stopping the pool discards queued tasks, makes their futures report broken promises, and joins running work. TaskGroup and ThreadPool::wait/get let waiting workers execute the same queue, so a full set of file writers can still complete nested gzip work. TaskGroup also waits for unfinished jobs during exception unwinding before borrowed input buffers or local state can be destroyed. Completed operations keep the pool alive for subsequent tasks.

gzip uses 1 MiB raw DEFLATE jobs with the preceding 32 KiB dictionary and combines them into one standard gzip member. zstd uses its native multithreaded compressor and one lazily created, process-wide ZSTD_threadPool shared through ZSTD_CCtx_refThreadPool. That static-library API accepts zstd's own pool type. It does not accept the C++ task executor. Each compression context remains independent; output remains a standard single zstd frame.

## Voxel backends

`Voxel.config.backend` accepts `"gpu"` (default) or `"cpu"`. `resolve_backend` initializes the selected GPU device before processing and returns the CPU backend if initialization throws. That one backend instance is then used for cluster filtering, voxel generation, and navigation dilation. Explicit CPU processing never initializes a GPU device. After resolution, compute errors propagate and empty GPU results stay empty; there are no per-operation CPU retries. GPU dilation uses the GPU HAL's device-limited batching. Unknown backend names, invalid configuration, and CPU failures still report errors.

The internal `Backend` interface is the common adapter for voxel generation, dilation, backend names, and GPU requirements. `backend_cpu.cpp` and `backend_gpu.cpp` contain the implementations; `backend.cpp` owns initialization fallback. `requires_gpu` only inspects the request so the pipeline can set its top-level GPU index before `resolve_backend` borrows the internal GPU context. That acquisition initializes the selected device or reuses its existing context; the pipeline declares `gpu::DeviceGuard` before its tasks so all task resources are destroyed before the context is released. Shared geometry preparation, bounds, and filtering stay in `voxelize.cpp`.

CPU generation follows the historical TypeScript worker's 16 x 16 x 16 voxel batches, closest-point Gaussian evaluation, 1/255 contribution cutoff, and Beer-Lambert density accumulation. Small inputs use the same accumulated-density algorithm. CPU and GPU can differ at boundaries: GPU retains sub-threshold contributions and stops density accumulation at 7; CPU stops once the requested opacity is reached.

CPU candidate generation counts and scatters into one shared packed index buffer. Evaluation sorts each batch's indices into input order, dynamically assigns batches to the process-wide pool, and keeps density scratch local to each job. At most one job per pool worker is queued per phase; sparse output masks are merged after jobs finish. Geometry is shared with filtering without copying source colors or SH coefficients. The old per-task `cpuWorkerCount` option is not used.

`voxel_fallback_contracts` checks backend configuration and, on hosts without an available GPU (such as headless CI or Vulkan environments with missing drivers), complete fallback pipelines including a single fallback warning per task and output equivalence to explicit CPU execution. The existing CPU-only contracts continue to reject GPU initialization. Opt-in GPU tests verify successful GPU selection, empty-result preservation, and propagation of later voxelization and dilation failures.

## Layout and ownership

- include/splat and src/splat: canonical Gaussian/Splat storage, bounds, LOD generation, and block partitioning.
- include/io and src/io: IFile and concrete PLY, SPZ, SPLAT, SOG, ESZ, KSPLAT, LCC, and LCC2 readers/writers; format registration, ZIP resources, and HTTP assets.
- include/codec and src/codec: image and compression libraries. Large payloads use parallel zstd or gzip compression.
- include/spatial and src/spatial: clustering and SH transforms over native splats.
- include/gpu, src/gpu, and shaders: `context.cpp` manages device selection and the single context's lifetime; `compute.cpp` implements the generic HAL; `d3d12_context.h/.cpp` (Windows only) and `vulkan_context.h/.cpp` implement native Direct3D 12 and Vulkan resources and commands. Clustering and voxel algorithms remain in their task modules.
- include/pipeline and src/pipeline: BaseTask, concrete task implementations, task registration, and TaskContext resource ownership.
- include/voxel and src/voxel: CPU/GPU voxel generation, navigation topology, sparse octrees, and collision meshes.
- include/utility and src/utility: shared thread pool and logger.

Namespaces use splat_transform with module namespaces; types use PascalCase, functions and variables use snake_case, constants use UPPER_SNAKE_CASE, and private fields use a trailing underscore. Use `this->` for the current object's non-static data members and member function calls. Formatting follows .clang-format. The check-format CMake target is available when clang-format is installed; .clang-tidy provides naming checks.

IFile defines reading and writing against Splat. Each format reports its configured version’s SH limit through `max_sh_degree()` and owns its decoding, encoding and options. The registry handles extensions and aliases. ZIP metadata selects a registered reader, and LCC2 child resources use the same interface. Read.maxShDegree limits SH allocation during decoding while preserving the source format's record layout. Unsupported writes fail through the format contract.

BaseTask defines execution and GPU requirements. The runner validates registered task names, executes tasks, and releases resources; each task implements its own behavior. TaskContext shares retained resources and aliases. A task that replaces or releases its sole input owner can move the Splat directly into LOD generation or selection. Tasks resolve configuration paths through the `PathResolver` in `TaskContext`. It selects the path base for each version and expands the directory placeholders defined by V2 before filesystem access.

Gaussian is the canonical per-point record throughout reading, modification, LOD, voxel processing, and writing. It retains scale and rotation; covariance and point bounds are computed when used. SH coefficients keep RGB interleaved, with a variant of inline SH0 storage and unique_ptr-owned higher bands. SH rotation works directly on this storage. Clustering and GPU upload borrow native Gaussian records through span-based views; centroid and label matrices use Eigen row-major storage. Quantization borrows scalar attributes without allocating full-cloud columns. GPU upload and compressed formats use only their required working buffers.

## Logging

utility::Logger keeps the TypeScript CLI's task prefixes and message formats. Scoped prefixes and silence settings restore on return or exception. Timers use a monotonic clock and retain the task and encoding-stage labels. Each message snapshots the logger state under a mutex, then uses std::osyncstream to write and flush a complete line. Bundle writes suppress per-file encoding detail while reporting each output path and its sequence number.

Information, progress, and timing logs go to stdout; warnings and errors go to stderr. The Node wrapper inherits both streams during pipeline execution. The standalone --list-gpu command emits a JSON device array and returns from main before pipeline execution. Read counts, LOD targets/results, per-level counts, and bundle progress are calculated from the actual resources and output layout. Production code does not expose profiling switches, memory-budget overrides, or test-only scheduler inspection.

## Validation

```sh
ctest --preset x64-windows-static
cmake --preset x64-windows-static -DSPLAT_TRANSFORM_TEST_GPU=ON
cmake --build --preset x64-windows-static
ctest --preset x64-windows-static
```

GPU tests are opt-in locally and require a working Direct3D 12 or Vulkan device (pass `--gpu <index>` to target a specific adapter from `--list-gpu`). CI enables `-DSPLAT_TRANSFORM_TEST_GPU=ON` across all native platforms (`sog_gpu_contracts`, `gpu_contracts`, and `compute_contracts`): Windows runs under `SPLAT_TRANSFORM_D3D12_WARP=1` (with `SPLAT_TRANSFORM_D3D12_WARP=0` on `voxel_cpu_contracts` and `voxel_fallback_contracts`), Linux uses the container's Mesa lavapipe Vulkan driver, and macOS uses MoltenVK on Apple silicon. The e-means tests check nearest-label ties across tiles, weighted EMA updates, splits, wrapping batches and closing means. Run `splat_transform_gpu_tests --large` and `splat_transform_sog_tests --gpu --large` separately to exercise palette labels above 65,535, and voxel candidate generation and dilation across the 65535-workgroup X boundary. They require additional host and device memory. Default CI tests cover formats, task contracts, compression, CPU topology, concurrent first pool access, nested scheduling, task lifetime during exceptions, and the embedded shader modules' storage strides, member offsets, push constants, and shared-memory sizes without initializing a GPU backend. Linux also checks that required GLIBC versions do not exceed 2.35 and that the executable has no dynamic libstdc++, libgcc, or Vulkan loader dependency.

Real-scene native E2E regression tests live under `tests/e2e/` (`datasets.json`, `run.mjs`, `verify.mjs`, `verify.test.mjs`, and `baselines/*.json`) and run in `.github/workflows/build-native.yaml` directly against each built native executable. They exercise `--list-gpu`, `AutoLod`, `AutoChunkLod`, `Split` (default octree split on `bear` and `splitNormal: "Z"` planar split on `xiaozhen`), and a multi-batch (>64 MiB) PLY streaming roundtrip, comparing generated logs, output file counts, and `lod-meta.json` structure and ranges with cross-platform tolerances (1 point or 1% for generated counts and nonzero offsets; `1e-4` absolute or relative for bounding-box coordinates). Run them locally with:

```sh
node --test tests/e2e/verify.test.mjs
node tests/e2e/run.mjs
```

Use `--update-baselines` after intentional output changes and recheck across platforms before adjusting tolerances. The npm wrapper package contains no tests or benchmark harnesses.
