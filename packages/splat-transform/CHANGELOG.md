# Changelog

## DEV

- Migrate the native `splat-transform` runtime to pure single-file C++23 modules (`.cppm` + `import std;`), removing `include/` and all `.h`/`.inl`/`.cpp` library headers and out-of-line splits: consolidate all runtime subsystems (`utility`, `storage`, `gpu`, `codec`, `splat`, `spatial`, `io`, `voxel`, and `pipeline`) into single-pass declaration-as-definition module units using module linkage in place of `detail` and anonymous namespaces, wrap `Eigen`, `nlohmann::json`, and `ankerl::unordered_dense` as standalone third-party modules (`splat_transform.third_party.*`), emit DXC-compiled HLSL compute shaders and `cluster` specialization variants as 58 granular `splat_transform.shaders.*` `.cppm` modules with leaf-only imports and `ONLY_IF_DIFFERENT` incremental publishing, and eliminate 15 header-era PIMPL heap indirections across GPU resources (`Buffer`, `ComputePipeline`, `DescriptorTable`, `CommandList`, `Fence`), `ScratchStore`, `ZipArchive` / `ZipStreamWriter`, `Resources`, and `CpuLodCloud` / `GpuLodSession` / `ClusterSession` / `EmeansGpu` / `VoxelSession`.
- Modernize native C++23 abstractions and containers: replace `std::function` callbacks and `std::make_shared<std::packaged_task>` / stream wrappers with `std::move_only_function` across `ThreadPool`, `StreamReader`, `codec` streaming, GPU device registries, and HTTP transfers; unify `SplatChunkReadView` and `SplatChunkWriteView` into a single `Deducing this` `SplatChunkView<bool Writable>` alongside `this Self&&` accessors on `Gaussian`, `ShCoefficients`, `Splat`, `TieredArray`, and `Occupancy`; adopt `std::expected` for internal format/backend resolution, `std::byteswap` + `std::bit_cast` for endian-aware scalar codecs, `<locale>`-free `constexpr` ASCII case folding, `std::format`, `std::ranges` / `std::views` pipelines, `<=>` comparisons, `std::to_underlying`, and `std::unreachable`; and switch `io::Archive` to `ankerl::unordered_dense::map`.
- Raise the native CMake baseline to `4.5` (`CMakePresets.json` schema v13) with native `FILE_SET TYPE CXX_MODULES` and `cxx_std_23` `import std;` support across Visual Studio MSBuild on Windows and Ninja on Linux and macOS, and upgrade macOS `arm64-osx` builds to upstream LLVM/Clang 23 with statically linked `libc++.a` (`-nostdlib++`) matching Linux's Clang 23 static `libc++` toolchain.

## 2.10.0

- Add GPU-accelerated LOD generation for `AutoLod` and `AutoChunkLod` on Direct3D 12 and Vulkan (`splat::GpuLodSession`, splitting `splat_lod` into a top-level dispatcher plus `splat_lod_cpu` and `splat_lod_gpu` modules and defaulting to `backend: "gpu"` with automatic fallback to the double-precision `splat_lod_cpu` solver when GPU initialization fails or when VRAM, unified-memory budget, or single-buffer storage limits are insufficient): implement a pure-FP32 algebraically reformulated Gaussian fusion solver using log-domain opacity-area weights, local-origin and Sterbenz-stabilized covariance/quaternion differences, scaled 7×3 column-pivoted Householder QR merge edge costs, and 5-sweep one-sided quaternion-Jacobi SVD reconstruction, paired with a `B=16` super-leaf two-pass Karras LBVH (`K=16` Morton-window-seeded KNN with a sub-Morton duplicate-clump fast path), 6-round deterministic symmetric `InterlockedMin` matching with radix-sorted excess-pair capping, wave-size-agnostic HLSL SM 6.0 `WaveOps` / Vulkan subgroup prefix scans, 8-bit LSD radix sort, and AABB reductions, a two-slot pipelined command submission ring with ~48 ms `DispatchPacer` batching, `MemoryBudget::reserve_compute` L1-to-L2 eviction coordination via `TieredCache`, single-pass windowed 2D-sliced parallel L2 staging, and discrete-GPU VRAM-aware `AutoLod` block sizing (`recommend_gpu_single_lod_max_rows`) — cutting LOD stage time by ~4.9–5.2× on 9.84M-point SH3 `AutoLod` and ~3.0–3.4× on 9.84M-point SH3 `AutoChunkLod` (1.6–2.0× end-to-end under `"2GB"`–`"256MB"` tight memory limits), and accelerating 300.64M-point SH3 `AutoChunkLod` under `"8GB"` by 2.15× in the LOD stage (1.71× end-to-end).
- Optimize restricted-memory out-of-core execution and GPU module boundaries: add parallel bulk L1-to-L2 victim writeback (`PARALLEL_EVICT_BATCH_LIMIT = 64`) in `TieredCache::evict_if_over_budget()` and `TieredCache::evict_bytes()`; replace permanent thread-local Zstd contexts and scratch buffers in `ScratchStore` with an instance-scoped, `memoryLimit`-adaptive bounded `ZstdSlotPool` (lazily allocating contexts and freeing all retained buffers on store destruction, cutting `"2GB"`–`"256MB"` GPU `AutoChunkLod` and `AutoLod` peak working sets by 187–304 MiB and bringing `"256MB"` GPU `AutoChunkLod` peak working set from 790.8 MiB to 486.9 MiB); move `WriteAdmissionGate` scheduling (`AdmittedWriteLease`) onto the calling coordinator thread in `WriteTask` so `ThreadPool` workers never block in admission waits, eliminating nested LIFO work-helping deadlocks under tight `memoryLimit` budgets while keeping idle pool workers free for intra-file Morton ordering and compression (cutting `"256MB"` `AutoChunkLod` SPZ write time from 11.18 s to 4.42 s); and lift `gpu::drain_quietly` into `<gpu/compute.h>` to decouple `splat_lod_gpu` and `voxel::GpuWorkspace` from private `spatial` and CPU LOD headers.
- Add top-level pipeline `backend: "gpu" | "cpu"` (`PipelineConfig.backend`, exported as `ComputeBackend` and defaulting to `"gpu"`) inherited by `AutoLod`, `AutoChunkLod`, `Voxel`, and occupancy-backed `Filter` (`cluster` / `floaters`) tasks while preserving per-task `config.backend` overrides (`AutoLodConfig`, `AutoChunkLodConfig`, `FilterConfig`, and `VoxelConfig`), export `SplitNormal`, `AutoLodConfig`, `AutoChunkLodLevel`, and `AutoChunkLodConfig` from the TypeScript API, and add `--backend gpu|cpu` to the `lod:auto` and `lod:auto-chunk` CLI commands.
- Raise GPU compute HAL baselines to require Shader Model 6.0 `WaveOps` (`WaveLaneCountMin >= 4`, alongside Enhanced Barriers) on Direct3D 12 and Vulkan 1.2 compute subgroup operations (`subgroupSize >= 4` with `Basic`, `Vote`, `Arithmetic`, and `Ballot`, alongside `timelineSemaphore`) on Vulkan; consolidate adapter feature, limit, queue-family, and ReBAR-safe hardware UMA detection into single-pass `query_device_features` and `probe_physical_device` probes; and add `DeviceInfo::unified_memory`, `ComputeDevice::memory_info()` (`D3D12MA::GetBudget` / `vmaGetHeapBudgets`), and `within_budget` buffer allocation (`ComputeDevice::create_buffer`), removing `spatial::is_unified_memory_gpu`.
- Upgrade Linux native builds to Clang 23 with statically linked LLVM `libc++`, `libc++abi`, `libunwind`, and `compiler-rt` builtins on the Ubuntu 22.04 (`glibc 2.35`) baseline, and replace `std::osyncstream` (`<syncstream>` / `-fexperimental-library`) in `utility::Logger` with a mutex-guarded atomic single-line stream write and flush.

## 2.9.2

- Probe Linux CA certificate bundle files and hashed certificate directories at runtime (`io::probe_linux_ca_config`) before HTTPS transfers so static Linux binaries built on Ubuntu work across Debian/Ubuntu, RHEL/CentOS/Rocky/AlmaLinux/Fedora/Amazon Linux, openSUSE/SLES, Alpine, and NixOS without Ubuntu's compile-time `/etc/ssl/certs/ca-certificates.crt` path: honor `CURL_CA_BUNDLE`, `SSL_CERT_FILE`, and `SSL_CERT_DIR` (including colon-separated directory lists) before falling back to known distribution paths, clear missing `CURLOPT_CAINFO` / `CURLOPT_CAPATH` defaults with `nullptr` while keeping `CURLOPT_SSL_VERIFYPEER` enabled, and leave Windows Schannel and macOS SecTrust unchanged.

## 2.9.1

- Add an atomic per-`Splat` L1 prepin pool (`TieredCache::try_claim_prepin`, `ScopedPrepinClaim`, `PinnedChunks`, and `IFile::prepin_extra_bytes`) and drop double-counted `WriteTask` compute reservations so chunk bundle writes pin fitting chunks directly in L1 RAM from a single parallel L2 read pass instead of running out-of-core `Splat::select` permutations and L2 writebacks, cutting 300.64M-point SH3 `AutoChunkLod` `Write` time by about 45% (1.82×) under `"8GB"` with byte-identical output while retaining the out-of-core fallback for oversized single clouds.
- Optimize `block::split`, `SplitTask`, `ScratchStore`, and gzip streaming: decompose out-of-core scatter into order-agnostic `(leaf, dst_page)` tasks (`DstPageTask`) with per-window source-page reclamation (`TieredTable::reset_partition_pages`), add bit-exact split-plane upper-bound culling in octree/quadtree assignment, skip unused leaf compact bounding-box passes in `SplitTask` while parallelizing `Splat::compute_compact_bounding_box`, raise `ScratchStore`'s retained thread-local Zstd scratch cap to 20 MiB to avoid per-page OS allocations on SH3/SH4 pages, and replace double-buffered async gzip inflation in `StreamReader` with an input-sized multi-slot uninitialized ring buffer, cutting 300.64M-point SH3 `Split` time by about 27% (1.37×) and peak L2 disk usage by 34.5% under `"8GB"` with byte-identical output.
- Use a mean single-block working-set estimate (`estimate_lod_warning_bytes`) for `exceeds memoryLimit` stderr warnings while preserving conservative multi-block concurrency admission, and accept concurrent LPT bundle write progress ordering in the native E2E verifier.

## 2.9.0

- Add a schema-driven two-level (L1 RAM + L2 disk) paged storage engine (`storage::TieredTable`, `storage::TieredCache`, `storage::ScratchStore`, `storage::MemoryBudget`) backing `Splat` with 65,536-row pages split into tiered columnar SoA and row-major tuple partitions (`Hot` XYZ/alpha, `Warm` scale/quaternion and DC RGB, `Cold` higher-order SH, and `Archive` residency demotion for inactive resources and finished blocks), copy-on-write page sharing, 64-shard scan-resistant Clock eviction (`PinHint::Streaming`), and a Zstd-compressed positional L2 backing file under `<cacheDir>/splat-transform-cache-<pid>-<seq>` with automatic handle closure and session cleanup on exit.
- Add top-level pipeline `memoryLimit` and `cacheDir` options (plus matching `PipelineConfig` TypeScript fields) with `[Task:Memory]` startup logging and stderr warnings when an explicit limit exceeds 95% of available physical RAM, when the largest LOD block's estimated working set exceeds `memoryLimit`, or when removing the temporary L2 cache directory fails on exit: `memoryLimit` defaults to `80%` of currently available physical memory (honoring Windows JobObjects and Linux cgroup/RLIMIT caps) and accepts non-negative byte counts, case-insensitive `B`/`KB`/`K`/`MB`/`M`/`GB`/`G`/`TB`/`T`/`KiB`/`MiB`/`GiB`/`TiB` unit strings, percentages of total physical memory (e.g. `"50%"`), or `0` (`"0"`, `"0B"`, `"0GB"`) for unlimited pure in-memory mode; `cacheDir` resolves via `base` and V2 `${pipelineDir}` / `${workDir}` placeholders and defaults to the OS temp directory. Add pipeline backward liveness analysis (`analyze_liveness`) to automatically release dead intermediate keys, demote non-next-step resources to `Archive`, prune unused voxel caches, and skip redundant `Read` `geometry_hash` scans.
- Optimize LOD generation, spatial splitting, selection, and streaming for out-of-core and multi-core workloads: add a coordinator-driven `BlockAdmissionGate` in `splat_lod` with LPT block ordering and dynamic memory plus thread-token admission (`clamp(rows / 312500, 1, 10)`), replace LOD caches with a lossless 184-byte double-precision Eigen `GaussianCache` and 16-byte inline `SortEntry { key, u, v }` freeing `costs` and `edges` before sorting, share a parallel stable LSD radix sort (`utility::radix_sort` / `utility::radix_sort_inplace`) across LOD edge sorting, 30-bit Morton ordering (including SOG ordering), `SkeletonLod`, and 1D scalar codebook quantization, make `AutoLod` adaptively partition along `splitNormal` above a memory-budgeted 250K–3M point block threshold with immediate base-page release, and convert `block::split` and `Splat::select` to out-of-core bucketed streaming — enabling 300.64M-point SH3 `AutoChunkLod` (`lake.spz`, 24.02 GiB output) within a `"4GB"` limit (4.38 GiB peak working set, 2.89 GiB mean RSS, bit-exact across `"4GB"`/`"8GB"`/`"16GB"`/default budgets) and cutting 9.84M-point SH3 `AutoChunkLod` and `AutoLod` end-to-end times by about 2.5× and 3.1× compared with `2.8.0` (with `"512MB"` `AutoChunkLod` running at 640–665 MiB peak working set and bit-exact output).
- Unify native threading under `utility::threading` and scale automatic `cpuWorkers` to `clamp(effective_hardware_concurrency() - 1, 1, 256)` honoring OS CPU affinity, Windows multi-group (>64-core) processors and JobObject CPU rate caps, and Linux cgroup v1/v2 quotas; raise native SIMD ISA baselines to `x86-64-v3` (`/arch:AVX2` on Windows x64, `-march=x86-64-v3` on Linux/Unix x64) and `armv8.2-a` (`-march=armv8.2-a+crc+crypto`) on Linux ARM64; migrate gzip/deflate to `zlib-ng` native `zng_*` APIs with deterministic 1 MiB dictionary-chained parallel blocks; replace `Boost.Asio` and `liburing` with direct Win32 (`ReadFile`/`WriteFile` overlapped positional I/O) and POSIX (`pread`/`pwrite`) `FileStream` I/O, stage ZIP/SOG output entries via `libzip` (`ZipStreamWriter`), and adopt `ankerl::unordered_dense` across marching cubes, clustering, GPU pipeline caches, storage prototypes, and pipeline resource maps.
- Load `dxgi.dll`, `d3d12.dll`, and the bundled `D3D12/D3D12Core.dll` dynamically on Windows via `LoadLibraryExW` with zero static GPU DLL imports so CPU tasks start cleanly on headless Windows environments without graphics DLLs, fix non-16-byte-aligned `CommandList::fill` offsets on Direct3D 12, stage `d3d12SDKLayers.dll` in local Windows build trees when present for `SPLAT_TRANSFORM_D3D12_DEBUG=1`, and update `THIRD_PARTY_LICENSES.txt` (adding `zlib-ng` and `unordered_dense`, removing `Boost.Asio` and `liburing`, and retaining `zlib`).

## 2.8.0

- Replace `std::set` and `std::unordered_map` in `voxel_faces` (`collisionMesh: "faces"`) with six flat face buckets grouped per plane via counting sort (with sort fallback), reusable tight-bbox 2D `uint64_t` bitset greedy meshing (with sparse sorted-vector fallback), per-axis sorted `LinePoint` arrays for T-junction splits, and offline 3D-sorted vertex welding using Eigen integer vectors, cutting `Build collision mesh` time by about 67–68% (3.0–3.2×), end-to-end `collisionMesh: "faces"` time by about 59–61%, and peak host working set by about 664 MiB on a 9.84M-point PLY scene (~19.55M triangles) while keeping voxel octree outputs byte-identical.
- Fix `voxel_faces` convex ear-clipping when a quad edge contains two or more collinear T-junction vertices (`remaining >= 5`), eliminating unmatched half-edges (from ~940K to 0 on the 9.84M-point scene) to produce watertight collision meshes while preserving surface area and signed volume, and add geometry unit tests covering multi-word bitset spans, sparse fallbacks, and half-edge closure.
- Replace `std::set` and `std::unordered_map` in `marching_cubes` (`collisionMesh: "smooth"` / `true`) with a sorted flat active-block vector and three rolling Z-slice open-addressing edge tables using `Eigen::Vector4i` keys with generation-stamped O(1) clears, cutting `marching_cubes` time by about 45–51% (1.8–2.0×) on a 9.84M-point PLY scene (3.1M–13.6M vertices) while keeping vertex numbering and merged `collision.glb` outputs byte-identical, and add geometry unit tests covering adjacent Z-slice stitching, Z-slice gaps, table growth, and half-edge closure.
- Replace two-pass `std::unordered_map` and per-cell `std::vector<std::vector<uint32_t>>` allocations in `SkeletonLod` with flat `Eigen::Vector<int64_t, 3>` key sorting and direct attribute reduction (cutting `SkeletonLod` time by about 33% and peak host working set by about 298 MiB on a 9.84M-point PLY scene with byte-identical output), replace dense-index hash tables in `AutoChunkLod` with flat vectors (producing deterministic sorted `permanentFiles`), drop an unused `<unordered_map>` include from `ply.cpp`, and add `SkeletonLod` unit tests.
- Tighten native C++ header boundaries and include hygiene: expose generated SPIR-V headers under `<shaders/...>`, break the `codec`-to-`io` dependency, move `compression_stream.h` to `include/codec/`, lift `voxel::Occupancy` and occupancy filter entrypoints into `include/voxel/voxel.h`, move `ZipArchive` behind a Pimpl to keep `libzip` headers private, and enable CMake `VERIFY_INTERFACE_HEADER_SETS`.
- Refactor the native GPU compute HAL (`gpu::ComputeDevice`, `gpu::ShaderCode`, `gpu::DeviceRegistry`) for multi-backend execution: retain `CommandList::fill` across Vulkan and D3D12 (via a built-in `fill_buffer` compute shader), add `ComputeDevice::info()` and `gpu::pipeline_hash()`, centralize cross-backend validation (allowing byte-granularity copies and disjoint same-buffer ranges while rejecting overlapping conflicts, validating dispatch workgroup counts and storage range limits), warn and fall back to GPU `0` when a requested device index is out of range while adapters exist, isolate per-backend enumeration failures, and compile HLSL shaders through `shaders/abi.hlsli` into multi-backend `gpu::ShaderCode` headers carrying SPIR-V and (on Windows) signed DXIL payloads with precompiled specialization variants.
- Add a Windows-only Direct3D 12 compute backend using the DirectX 12 Agility SDK (`1.621.0`), Enhanced Barriers (`ID3D12GraphicsCommandList7::Barrier` + `D3D12MA::Allocator::CreateResource3`), D3D12MemoryAllocator, and WIL: prioritize D3D12 adapters before Vulkan during Windows enumeration (skipping adapters without Enhanced Barriers so older drivers fall back to Vulkan, while isolating Vulkan loader failures), support opt-in WARP enumeration via `SPLAT_TRANSFORM_D3D12_WARP=1` (enabled in Windows CI to run D3D12 GPU contract tests), add `ApiType.D3D12 = 1` with feature-level version decoding in the JS CLI, bundle `D3D12/D3D12Core.dll` in Windows platform packages, ensure optional-GPU tasks such as `Filter` (`cluster` / `floaters`) honor top-level pipeline `gpu` selection, and update GPU tests to support explicit backend selection.
- Update the native vcpkg baseline (`d1222eae6e`) across transitive dependencies and refresh `THIRD_PARTY_LICENSES.txt` with updated notices plus DirectX-Headers, DirectX 12 Agility SDK, D3D12MemoryAllocator, and WIL licenses.

## 2.7.0

- Store automatic SOG SH e-means features, weights, and labels in per-chunk resident Vulkan buffers within device binding and dispatch limits, removing the fixed 2 GiB search cap and falling back to power-of-two Lloyd clustering (up to 65,536 entries) only when device memory budget or allocation is insufficient.
- Track measured SH throughput across e-means palette trials to target ~48 ms Vulkan submissions (up to four chunks, two submissions in flight) without a static SH-term cap, avoiding compositor preemption slowdowns while scaling across SOG v2 and v3 palettes.
- Split projected long Lloyd clustering batches toward ~250 ms with reusable per-slice command recordings, runtime slow-wait backoff, and bounded 16,384-point tile-selection warmups while keeping two submissions in flight.
- Overlap initial resident point uploads with double-buffered staging, parallelize point packing and SH color-error scoring on the shared CPU pool, reuse per-centroid errors when growing palettes, stream e-means labels through a bounded (up to 16 MiB) host readback buffer, and treat Vulkan resource-creation and memory-map exhaustion as recoverable allocation failures.
- Hoist SOG codebooks and range metadata, compressed PLY chunk field bindings, LCC scale/SH bounds, and KSPLAT section checks out of per-Gaussian decode loops, scan PLY headers directly from `ByteReader`, and decode scalar reads without nested slice checks, cutting 9.84M-point SOG read time by about 44%.
- Remove per-Gaussian cross-band NaN propagation and SH count checks in `ShRotation`, dead LOD covariance clamps, and repeated Pass 3 voxel range validation on the CPU backend, reducing `Modify` SH3 rotation time by about 10%.
- Validate voxel options and grid specs upfront before Vulkan backend initialization, and drop redundant internal checks across Vulkan timeline submissions, GPU workspaces, SOG clustering sessions, file streams, and pipeline tasks.

## 2.6.0

- Read and write degree-4 spherical harmonics (SH4) in PLY, SOG v3, and SPZ v4. SH rotation and SOG palette clustering now handle degree-4 coefficients. `Read.maxShDegree` defaults to `4`, and `Modify.maxShDegree` treats larger limits as `4`.
- Warn when writing to a format with a lower SH limit. SOG v2, SPZ v3, USPZ, and ESZ retain up to SH3. SPLAT writes SH0. Bundle writes emit one warning if any file drops coefficients. Native file handlers expose their limit through `IFile::max_sh_degree()`.
- Add an optional fourth entry to `Write.shBits` for SPZ v4. The default is `[5, 4, 4, 4]`. Existing three-entry configurations use 4 bits for degree 4.
- Preserve repeated indices in `Select` output. `ReplaceAppend` applies replacements in input order, so the last patch point for a repeated index wins.
- Ignore unsupported `Modify.rgba` shapes, including arrays with fewer or more than four entries.

## 2.5.2

- Reduce Vulkan e-means clustering time for automatic SOG SH palettes by about 20%.
- Credit Faiss e-means under the MIT license.

## 2.5.1

- Add `Write.shBits` to set quantization bits independently for SH degrees 1, 2, and 3 in SPZ v3/v4, USPZ, and low-precision ESZ output. The array defaults to `[5, 4, 4]`, and each entry is clamped to 1–8 bits. High-precision ESZ uses fixed RGB widths of 11/10/11 bits for every degree.

## 2.5.0

- Size single-file SOG SH palettes with visibility-weighted e-means and `Write.colorError` (default `5`). Positive `Write.paletteSize` selects fixed-size Lloyd clustering and clamps to the format and point-count limits.

## 2.4.2

- Standardize path handling across platforms.

## 2.4.1

- Normalize `.` and `..` in resolved pipeline paths and use native path separators in CLI logs and file errors.
- Write `lod-meta.json` voxel references as UTF-8 paths relative to the directory containing `lod-meta.json`, using `/` separators on every platform.

## 2.4.0

- Add V2 pipeline paths with `pipelineDir` and `workDir` bases and V2-only `${pipelineDir}` / `${workDir}` placeholders. To migrate a V1 file while preserving its working-directory paths, set `"version": 2` and `"base": "workDir"`. An unrecognized integer version logs one warning and uses V2.

## 2.3.0

- Add the `Filter` pipeline task. `box` and `sphere` select Gaussian centers, `cluster` keeps Gaussians supported by the occupied component nearest the origin, and `floaters` removes Gaussians unsupported by occupied voxels. Retained Gaussians keep their input order and attributes, including spherical harmonic coefficients
- Export the `FilterMode` enum and `FilterConfig` type. JSON pipelines accept numeric modes `0` through `3` and case-insensitive mode names
- Reuse in-memory occupancy grids from earlier `Voxel` or `Filter` tasks on the same input or its ancestors. `cluster` and `floaters` require a matching `opacityCutoff` and prefer the requested `voxelResolution`, then the closest finer grid
- Build missing grids in memory using Vulkan when available, with CPU fallback if device initialization fails. Gaussian selection uses the shared CPU thread pool
- Store voxel occupancy in directly indexed bricks of 16 × 16 × 16 voxels, allocating masks only for partially occupied bricks
- Reduce median `Voxel` task time by 19.9–27.0% on CPU and 68.2–69.5% on Vulkan across three SPZ inputs compared with 2.2.0 (Windows x64, i7-14700K, 16 workers, RTX 5070). Peak host memory fell by 70–192 MiB, and both versions produced byte-identical voxel files on each backend
- Include the MIT license in each native npm package and update the bundled third-party notices

## 2.2.0

- Add SOG v3 input and output with exp-map quaternion textures, square-root opacity encoding, and 24-bit SH labels; retain v2 output by default and limit SH to degree 3
- Add `Write.paletteSize` and native `palette_size` for SOG SH palettes, with limits of `65536` for v2 and `262144` for v3; omit it or use `0` to retain automatic sizing capped at `65536`
- Reuse `Write.version` for SOG and SPZ output, falling back to SOG v2 or SPZ v3 for unsupported versions; rename native output fields to `version` and `compress_level`, with compression level applied only to SPZ
- Use `Eigen::Quaternionf` directly in native quaternion encoders and decoders, default Gaussian rotations to identity, and remove redundant LOD rotation normalization
- Preserve quaternion component signs during normalization and handle format-specific sign conventions during encoding, retaining legacy SPLAT output bytes

## 2.1.3

- Standardize native binary buffers, RGBA image storage, compression streams, and shader assets on `std::byte`; adapt pointers at codec library boundaries
- Use fixed-width integer types throughout native processing, retaining `size_t` for memory sizes and indices
- Decode byte-valued channels through `std::to_integer<uint8_t>` to preserve efficient MSVC vectorization after the `std::byte` migration
- Cache voxel compute pipelines in an `unordered_map` keyed by xxHash of static shader identity and pipeline configuration, avoiding bytecode copies and specialization sorting during lookup
- Add WebP and AVIF roundtrip coverage for RGBA dimensions, channel order, alpha, and lossless WebP output

## 2.1.2

- Rename the split pipeline task to `Split`; accept the legacy name `SplitSplatTask` only in the native C++ pipeline loader
- Move blocked LOD generation to `splat::lod::generate_blocked_lod` with `std::span<const SplatLevelParameters>`; parse JSON level settings in pipeline tasks
- Default SPZ compression to level `6` for both v3 gzip and v4 zstd; the v4 default changes from `7` to `6`, and explicit `compressLevel` values still override the default

## 2.1.1

- Modify `rgba` also accepts an object with optional `r`, `g`, `b`, and `a` channels; omitted channels keep their current values
- Modify writes only finite non-negative RGBA channels; negative and non-finite values are ignored instead of being written or rejected

## 2.1.0

- overlap SOG label readback with CPU centroid reduction, reuse caller-owned labels, and select a shared-memory tile from bounded samples for large resident clustering sessions
- distribute voxel candidate sorting across the shared CPU pool while preserving per-bin accumulation order
- reuse Voxel GPU buffers within each task and release them when the task completes, reducing retained memory during subsequent pipeline tasks
- separate task buffers from shared Vulkan device and kernel resources so Voxel and SOG clustering sessions manage their allocations independently
- release task-owned GPU resources before destroying the pipeline's GPU device
- require Vulkan 1.2 and `timelineSemaphore` support for GPU processing
- replace the exported `VulkanAdapter` type with `DeviceInfo` and its `backend` field with numeric `api: ApiType`; export `ApiType` with `Vulkan = 0`
- use global GPU device indices in `enumerateAdapters()` and pipeline `gpu`, and display API names and versions in `list:gpu`
- limit nanoflann KD-tree construction to one thread per LOD block while retaining parallel block processing through the shared CPU pool

## 2.0.2

- support top-level pipeline `cpuWorkers` for the shared CPU pool, capped at hardware concurrency minus one with a minimum of one worker
- remove per-Write `parallelCounts`; limit concurrent bundle writes to the shared CPU pool's worker count
- build voxel octrees from Morton-sorted contiguous arrays while preserving node order and serialized output
- recompute block offsets and counts after `Modify` deletes Gaussians, preserving empty block slots and correct local indices for subsequent edits
- preserve input order and repeated entries when identifying `Read` sources for LOD and voxel metadata association
- avoid rewriting LOD metadata when voxel paths only change order, and repair duplicate voxel references
- use hash-based containers for order-independent native lookups in pipeline resources, LOD assembly, and voxel processing

## 2.0.1

- resolve the Voxel backend before processing and select CPU for the entire task when Vulkan device initialization fails; keep the selected backend for filtering, generation, and navigation without per-operation CPU retries
- document all pipeline tasks, output replacement, LOD defaults, voxel encodings, compression, and JavaScript cancellation; recommend ESZ for chunk LOD

## 2.0.0

- migrate processing to a standalone C++20 executable built with CMake and vcpkg
- route native formats through IFile implementations and pipeline operations through BaseTask implementations
- unify processing on native Splat/Gaussian storage, move disposable task inputs, and remove column-based conversion copies
- keep SH0 inline, decode only retained SH bands, and rotate interleaved SH coefficients directly
- use float for migrated arithmetic and Eigen quaternions for rotations; retain double precision in the LOD covariance and edge-cost calculations
- replace Dawn/WebGPU with Vulkan-Hpp RAII compute; users provide the Vulkan loader and drivers, including MoltenVK on macOS
- retain CLI commands and version 1 pipelines; keep run(config) as a child-process wrapper
- remove custom JavaScript tasks, in-memory splat APIs, deep imports, Node native bindings, and cmake-js
- build Linux executables with Clang 21 on Ubuntu 22.04; link the C++ runtime and third-party libraries statically
- seed thread-local random engines on first use and reuse them for SOG clustering
- reuse SOG GPU resources across clustering iterations, overlap CPU texture encoding, and size batches from the available memory budget and device limits
- share one lazy CPU task pool across LOD, clustering, bundle output, SOG texture encoding, and gzip; support nested work and safe task cleanup on failure
- parallelize SOG archive member generation and reuse one zstd-native pool across compression contexts
- preserve the legacy nonnegative-w quaternion convention and zero-quaternion handling before format quantization
- read FlexLod score files from their actual byte range, fixing pooled Buffer offsets for short files
- support explicit CPU voxel generation, cluster filtering, and navigation dilation through the shared CPU pool; remove the former per-task `cpuWorkerCount` option
- report GPU voxelization and cluster-filter failures without automatic CPU retry in this release; retain navigation dilation fallback
- accelerate large gzip and zstd payloads with bounded parallel compression
- support unpacked SOG metadata and local textures through the native file reader
- retain all sections when reading multi-section KSPLAT files

- resolve SOG textures and LCC companion files relative to their metadata paths inside ZIP archives, including nested directories without explicit directory entries
- recognize any `.lcc` metadata filename inside a ZIP archive
- share ZIP path handling across SOG, LCC, and LCC2 while preserving selective resource extraction and LCC2 shared-file ranges

## 1.8.0

- read LOD0 and environment splats from LCC2 ZIP archives, including nested directories and shared-file ranges
- read unpacked LCC and LCC2 through their .lcc and .lcc2 metadata file paths
- read portable LCC files without requiring SH metadata
- upgrade yargs

## 1.7.7

- reduce native chunk splitting memory overhead by transferring Gaussian and SH storage instead of copying it
- reduce native LOD generation allocations by moving unmerged Gaussians and tightening intermediate buffer reservations

## 1.7.5

- upgrade yargs
- allow stdin input for pipeline mode
- fix ModifyTask Invalid array length

## 1.7.4

- fix CPU voxel worker startup

## 1.7.3

- make `writableToWeb` more robust
- fix precision may not enough during build_cache
- make `AutoChunkLod` level merging and permanent-file selection configurable with `merged` and `permanent`

## 1.7.2

- fix use `WritableStream` from `Writable` won't wait write finish
- simplify `split_box`

## 1.7.1

- split support reference normal axis
- merge small neighbor blocks
- strict gaussian validation, try make input valid.
- fix esz stream output

## 1.7.0

- rename files, move workers to standalone directories
- make native implementation more stable
- replace the legacy ZIP-based ESZ container with zstd-streamed ESZ v2 and add low- and high-precision layouts
- stream SPZ v3 writes and v4 reads with stricter validation
- replace buffered PLY and SPLAT decoding with streaming reads to reduce peak memory usage

## 1.6.3

- add `split` command
- replace `commander` with `yargs`
- use `Float32Array` instead of `Buffer` for splat output
- parallelize splat writes with workers
- add exception handle for native module

## 1.6.2

- reduce lod write out memory overhead
- rename native api

## 1.6.1

- allow import with extensions
- remove invalid data before merge

## 1.6.0

- add inject custom task.

## 1.5.2

- upgrade `fflate` to `^0.8.3`
- rebuild dawn with `D3D12`, `Vulkan` and `Metal` only.

## 1.5.1

- Add a `compression` option for voxel binary output with `none`, `gzip`, and `zstd` modes.
- Improve voxel robustness with a `filterCluster` fallback for weak default seeds and automatic dense bounds for scale outliers.
- sync dawn builds

## 1.4.2

- fix typo in `list:gpu` output

## 1.4.1

- add `list:gpu` command

## 1.4.0

- upgrade `commander` to `15.0.0`
- add `win32-arm64` pre build binary

## 1.3.2

- try fix linux-arm64 issues by upgrade clang

## 1.3.1

- fix block split

## 1.3.0

- update license to MIT and OPEN SOURCE

## 1.2.11

- Remove the `webgpu` dependency and switch to a self-built version.
- Optimize `k-means` computation with `vec4` alignment and simplified Euclidean distance calculation. Performance improves by about 50%.
- Optimize `clusterAverage` to reduce JavaScript-side overhead.
- Share the native thread pool.

## 1.2.10

- Add a prebuilt `osx-arm64` package.

## 1.2.9

- Improve the coding style by enabling `verbatimModuleSyntax` and `isolatedModules`, and migrate to `OXC`.
- Improve native module loading.
- Update the voxel output format version to 1.2. Add gzip compression and a compact encoding mode; both are disabled by default.
- Enable `filterCluster` prefiltering for voxel output by default.

## 1.2.8

- Upgrade to `typescript@^6.0.3`.
- Prevent `WebP` encoding from compressing fully transparent data.
- Add support for `spz v4` input and output. The default remains v3.
- Add support for `esz` input and output.

## 1.2.7

- Add `maxShDegree` parameter support to `ReadTask`.

## 1.2.6

- Add a CPU implementation for voxelization and optimize several algorithms.
- Optimize the voxel output format.

## 1.2.5

- Fix a LOD construction error when `SplatData.counts = 0`.

## 1.2.4

- Add support for generating voxel colliders.
- Add multitask support for AVIF encoding and decoding.
- Build the Linux version with glibc.
- Fix LOD chunk generation failures for small files.
- Optimize the logger.

## 1.2.3

- Optimize internal code and remove unused implementations.
- Update the `chunk-lod` forward box calculation to match application requirements.

## 1.2.2

- Add `libavif`.
- Reorganize the file structure and remove the `IData` structure.
- Fix delete failures caused by conflicts between `modify` and `chunk-lod`.

## 1.2.1

- Add `GPU` device selection support.
- Add `MortonSort` support to `write` to improve the compression ratio.

## 1.2.0

- Refactor CLI commands.
- Change the underlying implementation to composable pipeline tasks, reducing the number of saved files.
- Use double precision for intermediate calculations and remove invalid code.
- Add `getOrCreateDevice` for sharing GPU devices.
- Improve `auto-lod` so it stays closer to the target value.
- Optimize output.

## 1.1.2

- Add the nanogs search algorithm.
- Add the `--max-chunk-counts` parameter.

## 1.1.1

- Optimize LOD parameters to avoid long-running execution.

## 1.1.0

- Update CLI invocation parameters.
- Optimize `lod:auto` to avoid OOM issues caused by delayed memory release.
- Add the `lod:auto-chunk` command.
- Add exponential stepping support for multi-level LOD.
- Optimize `auto-chunk` output.

## 1.0.8

- Optimize Gaussian spatial partitioning.
- Optimize Gaussian bounding boxes and remove data with excessive offsets.
- Fix incorrect `quality` parsing for lossy `webP` encoding.
- Fix LOD command errors.
- Optimize `cluster_average` parallel granularity.

## 1.0.7

- Add support for SOG output.

## 1.0.6

- Optimize built-in LOD parameters.

## 1.0.5

- Optimize built-in LOD parameters.

## 1.0.4

- Fix an error when `create` parses `deletedIndicesBitMap`.

## 1.0.3

- Optimize `autoLod` results and implementation.

## 1.0.2

- Add streaming parsing and writing support to reduce memory usage.
- Add `autoLod` support for generating LOD results from 3DGS data.
    - `splat-transform lod --type auto --ratio 0.3 simiao.ply simiao-lod.spz`

## 1.0.1

- Add `bin.est` to avoid conflicts when used together with `@playcanvas/splat-transform`.

## 1.0.0

- Publish the first stable package.
