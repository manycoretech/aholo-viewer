export type TaskType =
    | 'Read'
    | 'Write'
    | 'Modify'
    | 'Filter'
    | 'Select'
    | 'ReplaceAppend'
    | 'ExtractLodLevel'
    | 'SkeletonLod'
    | 'FlexLod'
    | 'AutoLod'
    | 'AutoChunkLod'
    | 'Split'
    | 'Voxel';

export interface WriteConfig extends Record<string, unknown> {
    input: string;
    output: string;
    version?: number;
    compressLevel?: number;
    highPrecision?: boolean;
    /** SH quantization bits by degree, clamped to 1–8. Defaults to [5, 4, 4, 4]. An omitted fourth entry defaults to 4. */
    shBits?: [degree1: number, degree2: number, degree3: number, degree4?: number];
    enableMortonSort?: boolean;
    paletteSize?: number;
    colorError?: number;
}

/** Optional extensions to Modify; output remains an alias of the modified input. */
export interface ModifyConfig extends Record<string, unknown> {
    input: string;
    output: string;
    modifyPaths?: string[];
    /** RGBA tuple, or optional channels. Omitted channels keep their values; only finite non-negative values are written. */
    rgba?:
        | [number, number, number, number]
        | {
              r?: number;
              g?: number;
              b?: number;
              a?: number;
          };
    /** Maximum retained SH degree, capped at 4. */
    maxShDegree?: number;
}

/** Copy one point per index in input order into an independent splat resource. */
export type SelectConfig = {
    input: string;
    output: string;
} & ({ indices: number[]; indicesPath?: never } | { indicesPath: string; indices?: never });

export enum FilterMode {
    Box = 0,
    Sphere,
    Cluster,
    Floaters,
}

/** Filter Gaussian centers or select Gaussians supported by an occupancy grid. */
export interface FilterConfig extends Record<string, unknown> {
    input: string;
    output: string;
    mode: FilterMode | keyof typeof FilterMode | Lowercase<keyof typeof FilterMode>;
    box?: { min: [number, number, number]; max: [number, number, number] };
    sphere?: { center: [number, number, number]; radius: number };
    cluster?: {
        /** @default 1.0 */
        voxelResolution?: number;
        /** @default 0.999 */
        opacityCutoff?: number;
        /** @default 0.1 */
        minContribution?: number;
    };
    floaters?: {
        /** @default 0.05 */
        voxelResolution?: number;
        /** @default 0.1 */
        opacityCutoff?: number;
        /** @default 0.004 */
        minContribution?: number;
    };
}

/** Replace indexed points with the patch prefix, then append its remainder. */
export interface ReplaceAppendConfig extends Record<string, unknown> {
    input: string;
    patch: string;
    output: string;
    sourceIndices: number[];
}

/** Copy metadata intervals from an in-memory LOD bundle in tree order. */
export interface ExtractLodLevelConfig extends Record<string, unknown> {
    input: string;
    output: string;
    /** Required zero-based level; no implicit level 3 default. */
    level: number;
}

/** Voxel generation and navigation use the selected backend throughout. */
export interface VoxelConfig extends Record<string, unknown> {
    input: string;
    output: string;
    /** Defaults to gpu; initialization failure selects CPU for the complete task. Explicit CPU does not initialize a GPU backend. */
    backend?: 'cpu' | 'gpu';
    voxelResolution?: number;
    opacityCutoff?: number;
}

/** JSON task configuration consumed by the standalone executable. */
export interface PipelineTask {
    id: string;
    type: TaskType;
    config: Record<string, unknown>;
    release?: string[];
}

export interface PipelineConfig {
    version: 1 | 2;
    /** Base for relative filesystem paths. V2 files default to pipelineDir. V1 and stdin default to workDir. */
    base?: 'pipelineDir' | 'workDir';
    /** Global index from enumerateAdapters(), shared across graphics APIs; out-of-range indices warn and fall back to 0 when a GPU is available. */
    gpu?: number;
    /** Positive integer worker count capped at max(1, effective_hardware_concurrency() - 1). Omit for automatic sizing: clamp(effective_hardware_concurrency() - 1, 1, 256), honoring OS affinity, Windows processor groups/JobObjects, and Linux cgroup quotas. */
    cpuWorkers?: number;
    /** Two-level RAM + disk cache memory budget. Accepts 0 (or "0", "0B", "0GB") for unlimited pure in-memory mode, a positive integer byte count, a case-insensitive B/KB/K/MB/M/GB/G/TB/T/KiB/MiB/GiB/TiB size string, or a percentage of total physical RAM (e.g. "50%"). Omit to default to 80% of currently available physical RAM. */
    memoryLimit?: number | string;
    /** Optional parent directory for the L2 disk cache session folder, resolved via base and V2 ${pipelineDir} / ${workDir} placeholders and removed on exit. Omit to use the OS temp directory. */
    cacheDir?: string;
    tasks: PipelineTask[];
}

/** Serialized values must match gpu::ApiType in the native executable. */
export enum ApiType {
    Vulkan = 0,
    D3D12 = 1,
}

export interface DeviceInfo {
    /** Zero-based index across all APIs in this enumeration. */
    index: number;
    name: string;
    api: ApiType;
    /** API-specific raw version supported by the device; decode according to api. */
    apiVersion: number;
    vendorId: number;
    deviceId: number;
    /** Backend-reported identifier; use index for device selection. */
    uuid: string;
}
