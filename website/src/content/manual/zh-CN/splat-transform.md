---
title: splat-transform
description: splat-transform 使用指南、任务参数与输出格式。
order: 5
---

## 背景

`splat-transform` 是面向 Aholo Viewer 的 3DGS 处理工具，用于格式转换、数据选择与修改、LOD 生成和体素碰撞体生成。npm CLI 将命令转换为 JSON pipeline，再交给独立 C++ 进程执行。

## 环境需求

- npm CLI 和 JavaScript 接口需要 Node.js >= 22.22.1；独立可执行文件无需 Node.js。
- Windows：Windows 22H2+，x86_64 或 ARM64。
- Linux：x86_64 或 ARM64，Ubuntu 22.04 / glibc >= 2.35；C++ 运行库静态链接。
- macOS：macOS 13+，苹果芯片 ARM64。
- CPU 指令集基线：`x86_64` 需要 `x86-64-v3`（AVX2）；Linux `ARM64` 需要 `armv8.2-a`。
- GPU 加速在 Windows 上支持 Direct3D 12（安装包自带 DirectX 12 Agility SDK `D3D12Core.dll`，需要支持 Shader Model 6.0 与 Enhanced Barriers 的显卡驱动，优先于 Vulkan；不支持 Enhanced Barriers 的旧驱动会自动跳过并由 Vulkan 兜底）和 Vulkan 1.2+；Linux 和 macOS 使用 Vulkan 1.2+。使用 Vulkan 时需要用户自行安装 Vulkan 1.2+ loader、支持 Vulkan 1.2+ 的计算设备以及 `timelineSemaphore` 特性（macOS 需要支持上述要求的 MoltenVK）；安装包不携带 Vulkan 运行时或 GPU 驱动。

含 SH 系数的 SOG 输出使用 GPU 聚类，设备初始化失败时任务报错；SH0 SOG 编码可在 CPU 上执行。其他格式转换和 LOD 处理无需 GPU。在 Windows 上，`d3d12.dll`、`dxgi.dll` 和 `vulkan-1.dll` 仅在执行 GPU 任务或 `list:gpu` 时按需加载，因此 CPU 任务可在未安装图形 DLL 的无头（headless）Windows 环境中正常运行。Voxel 的后端和回退规则见 [Voxel](#voxel)。

运行 `splat-transform list:gpu` 查询可用 GPU 设备。Windows 枚举时优先列出 Direct3D 12 设备再列出 Vulkan 设备，且各后端枚举错误相互隔离（Vulkan loader 缺失或异常时仍会正常列出 D3D12 设备）。Vulkan 枚举只保留支持计算队列与 `timelineSemaphore` 的设备；实际设备初始化与显存检查在 GPU 任务启动时执行。从仅含 Vulkan 的旧版本或旧版 Dawn 迁移时，应重新确认保存的 GPU 下标。

## 格式说明

### 输入格式

| 格式                    | 说明                                                               |
| ----------------------- | ------------------------------------------------------------------ |
| `ply`、`compressed.ply` | 标准 PLY 和 SuperSplat 压缩 PLY。                                  |
| `splat`、`ksplat`       | SPLAT 和 KSPLAT；KSPLAT 可包含多个 section。                       |
| `spz`、`uspz`           | SPZ 和未 gzip 压缩的 SPZ。                                         |
| `sog`、`meta.json`      | SOG 压缩包或未打包的 SOG 元数据。                                  |
| `esz`                   | ESZ v2，支持低精度和高精度布局。                                   |
| `lcc`、`lcc2`           | 传入元数据文件；LCC2 读取 LOD0 和环境高斯。                        |
| `zip`                   | 包含 LCC、LCC2 或 SOG 资源的 ZIP，不是任意高斯文件的通用批量输入。 |

未打包 SOG/LCC/LCC2 的伴随资源相对于元数据文件解析。ZIP 内的资源相对于包内元数据路径解析，支持嵌套目录。Pipeline 任务的文件路径由顶层 `base` 决定。

### 输出格式

| 格式           | 说明                                                                |
| -------------- | ------------------------------------------------------------------- |
| `ply`、`splat` | 标准 PLY 和 SPLAT。                                                 |
| `spz`、`uspz`  | SPZ v3/v4，以及未 gzip 压缩的 SPZ v3；版本由 [Write](#write) 配置。 |
| `sog`          | SOG；有 SH 系数时需要 GPU。                                         |
| `esz`          | ESZ v2；`highPrecision` 控制精度。推荐用于分块 LOD。                |
| LOD / 分块目录 | 由 `AutoChunkLod` 或 `Split` 生成，再由 `Write` 写出。              |
| 体素目录       | 由 `Voxel` 直接写出元数据、体素二进制及可选碰撞 GLB。               |

## 安装与命令行

```bash
npm install @manycore/aholo-splat-transform -g
splat-transform create input.ply output.esz
splat-transform lod:loading --ratio 0.1 input.ply loading.ply
splat-transform lod:flex --score scores.bin --ratio 0.3 input.ply selected.esz
splat-transform lod:auto --ratio 0.3 input.ply simplified.esz
splat-transform lod:auto-chunk --type esz --max-chunk-counts 400000 input.ply lod-output
splat-transform split --type esz --max-chunk-counts 400000 input.ply split-output
splat-transform list:gpu
splat-transform pipeline.json
```

| 命令             | 对应任务与参数                                                               |
| ---------------- | ---------------------------------------------------------------------------- |
| `create`         | `Read → Modify → Write`，用于格式转换。                                      |
| `lod:loading`    | `SkeletonLod`；可选 `--ratio`。                                              |
| `lod:flex`       | `FlexLod`；必填 `--score`，可选 `--ratio`。                                  |
| `lod:auto`       | `AutoLod`；可选 `--ratio`、`--split-normal`。                                |
| `lod:auto-chunk` | `AutoChunkLod`；必填 `--type`，可选 `--max-chunk-counts`、`--split-normal`。 |
| `split`          | `Split`；必填 `--type`，可选 `--max-chunk-counts`、`--split-normal`。        |
| `list:gpu`       | 列出可用 GPU 设备下标、名称、图形 API 及版本。                               |

`--type` / `-t` 接受 `ply`、`spz`、`splat`、`sog`、`esz`。`--split-normal` 接受 `None`、`X`、`Y`、`Z`，不区分大小写，或对应数字 `0`、`1`、`2`、`3`。指定参考轴可使分块沿该轴保持完整，例如 `Y` 用于保留竖直方向。复杂参数使用 pipeline 配置；单个命令的帮助可通过 `splat-transform lod:flex --help` 等方式查看。

npm CLI 和独立可执行文件都接受 pipeline 文件或 `-` 标准输入。独立可执行文件只提供 pipeline、`--list-gpu`、`--help` 和 `--version` 入口，上述命令别名由 npm CLI 提供。

```powershell
Get-Content -Raw pipeline.json | splat-transform -
```

## Pipeline 描述与资源生命周期

```json
{
    "version": 2,
    "base": "pipelineDir",
    "gpu": 0,
    "tasks": [
        { "id": "read", "type": "Read", "config": { "inputs": ["input.ply"], "output": "source" } },
        {
            "id": "lod",
            "type": "AutoChunkLod",
            "config": { "input": "source", "output": "lod", "type": "esz" },
            "release": ["source"]
        },
        { "id": "write", "type": "Write", "config": { "input": "lod", "output": "lod-output" }, "release": ["lod"] }
    ]
}
```

| 字段              | 类型 / 默认值                             | 说明                                                                                                                        |
| ----------------- | ----------------------------------------- | --------------------------------------------------------------------------------------------------------------------------- |
| `version`         | `1` 或 `2`                                | 必填。新配置使用 `2`。                                                                                                      |
| `base`            | `"pipelineDir"` 或 `"workDir"`            | 相对路径的基准。V2 文件默认 `pipelineDir`，标准输入默认 `workDir`。其他字符串会触发一行警告并回退到 `pipelineDir`。         |
| `gpu`             | `number` / `0`                            | `list:gpu` 或 `enumerateAdapters()` 返回的设备下标；实际 GPU 工作开始时使用，存在可用设备但下标越界时输出警告并回退到 `0`。 |
| `cpuWorkers`      | 正整数 / 自动选择                         | 全局 CPU 线程池的工作线程数；超过有效硬件线程数减一时自动截断，至少为 1。                                                   |
| `memoryLimit`     | `number \| string` / 可用物理内存的 `80%` | 二级缓存（RAM + 磁盘）的内存预算上限；设为 `0` 或 `"0"` 表示不限制内存（纯内存模式）。                                      |
| `cacheDir`        | `string` / 系统临时目录                   | 二级缓存临时会话目录的父目录，按 `base` 与 V2 `${pipelineDir}` / `${workDir}` 占位符解析，进程退出时自动清理。              |
| `tasks`           | `PipelineTask[]`                          | 按数组顺序执行；任务失败时终止后续任务。                                                                                    |
| `tasks[].id`      | `string`                                  | 任务日志标识，TypeScript 接口要求提供。                                                                                     |
| `tasks[].type`    | `string`                                  | 下文列出的任务名称，区分大小写。                                                                                            |
| `tasks[].config`  | `object`                                  | 对应任务的参数。                                                                                                            |
| `tasks[].release` | `string[]` / `[]`                         | 当前任务成功完成后删除这些内存资源键。                                                                                      |

`cpuWorkers` 为可选字段，在执行任务前配置，线程池仍在首次使用时创建，供 LOD、聚类更新、文件写出、CPU 体素和 gzip 等任务共享。显式正整数的上限仍为 `max(1, effective_hardware_concurrency - 1)`；例如有效硬件线程数为 28 时最多使用 27 个工作线程。省略时默认取 `clamp(effective_hardware_concurrency - 1, 1, 256)`（遵守操作系统进程亲和性、Windows 多处理器组及 JobObject CPU 速率上限、Linux cgroup v1/v2 CPU 配额），替代原有的 `1–16` 上限。启动日志会显示生效的线程数；0、负数、小数及非整数类型会报错。zstd 使用独立线程池，并以相同线程数初始化。

`memoryLimit` 支持非负整数字节数、不区分大小写的容量单位字符串（`B`、`KB`/`K`、`MB`/`M`、`GB`/`G`、`TB`/`T`、`KiB`、`MiB`、`GiB`、`TiB`，如 `"8GB"`、`"512MB"`）或物理总内存百分比（如 `"50%"`，遵守容器 cgroup 与 Windows JobObject 内存上限；`"0%"` 及负数会报错）。省略 `memoryLimit` 时默认使用当前可用物理内存的 `80%`；设为 `0`（或 `"0"`、`"0B"`、`"0GB"`）启用无限制的纯内存模式，不会创建临时缓存目录，也不会向磁盘溢写数据页。启用预算（`memoryLimit > 0`）时，非活跃资源与冷列数据页（如高阶 SH）会自动经 Zstd 压缩后溢写到独立会话目录 `<cacheDir>/splat-transform-cache-<pid>-<seq>`，同时文件读取器、`AutoLod` / `AutoChunkLod` 分块准入以及 bundle `Write` 并发均按同一预算协同调度。pipeline 退出时会自动关闭所有临时句柄并删除会话目录。启动日志（`[Task:Memory]`）会输出生效预算；若显式配置的 `memoryLimit` 超过当前可用物理内存的 `95%`，会向 stderr 输出警告。此外，若最大 LOD 分块的估算工作集超过 `memoryLimit`（逐块执行期间可能短暂超出预算），或退出时删除临时缓存目录失败，也会向 stderr 输出警告。

同一 pipeline 的 GPU 任务复用所选设备上下文，首次需要 GPU 计算时才初始化，pipeline 结束时释放。SOG 聚类和 Voxel 的工作缓冲在各自计算过程中复用，完成后由任务释放。每次 `run()` 启动独立原生进程，设备上下文和工作缓存不跨调用共享。

`cacheDir`、`Read.inputs`、`Write.output`、`Voxel.output`、`Modify.modifyPaths`、`Select.indicesPath` 和 `FlexLod` 的 `scorePath`、`originalIndices` 都使用 `base` 与 V2 `${pipelineDir}` / `${workDir}` 占位符解析。绝对路径直接使用。`Read.output`、处理任务的输入输出和 `release` 引用内存资源键，按原字符串匹配。

`${pipelineDir}` 和 `${workDir}` 是 V2 专用的路径占位符，分别表示配置文件所在目录和进程工作目录。例如，`"inputs": ["${pipelineDir}/data/input.ply"]` 从配置旁读取，`"output": "${workDir}/out/result.ply"` 写到启动目录。通过 `-` 或 JavaScript `run()` 从标准输入传入配置时，两个变量均指向子进程的工作目录。`run(config, { cwd })` 可以指定该目录。

同名 `output` 会替换原资源键。`Modify` 原地修改输入，即使使用不同的 `output`，两者仍指向同一资源。需要保留原数据时，先用 `Select` 或 `ExtractLodLevel` 创建独立副本。`Write` 只读内存资源，但会写入或替换磁盘文件；多次写出应在最后一次使用后再 `release`。不要在任务的 `release` 中删除后续仍要使用的输出键。

日志、进度和计时输出到 stdout，警告和错误输出到 stderr。独立可执行文件成功退出为 `0`，pipeline/I/O 失败为 `1`，命令行参数错误为 `2`。失败不回滚此前已完成的磁盘输出。

## 任务参考

除 `Read`、`Write`、`Voxel` 的路径字段外，各任务的 `input` 和 `output` 均为必填内存资源键。

### Read

读取多个输入并合并，保留输入块顺序供 `Modify.modifyPaths` 使用。

| 参数          | 类型 / 默认值                 | 说明                                            |
| ------------- | ----------------------------- | ----------------------------------------------- |
| `inputs`      | `string[]`，必填              | 输入文件路径。                                  |
| `output`      | `string`，必填                | 输出资源键。                                    |
| `maxShDegree` | `0 \| 1 \| 2 \| 3 \| 4` / `4` | 最多保留的 SH 阶数；不会生成输入中不存在的 SH。 |

### Write

将单个 splat 写入文件，或将 LOD / 分块 bundle 写入目录。格式由输出文件扩展名或 bundle 中的文件名决定。

| 参数               | 类型 / 默认值         | 说明                                                                                                                                                            |
| ------------------ | --------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `input`            | `string`，必填        | 输入资源键。                                                                                                                                                    |
| `output`           | `string`，必填        | 单文件路径或 bundle 输出目录。                                                                                                                                  |
| `enableMortonSort` | `boolean` / `true`    | 写出前按 Morton 顺序排列；要求保留区间顺序的 bundle 文件会强制关闭。                                                                                            |
| `version`          | `number` / 按格式     | SOG 支持 `2`、`3`，默认 `2`；SPZ 支持 `3`、`4`，默认 `3`。不支持的版本回退到该格式默认值；`.uspz` 固定输出未压缩的 v3。                                         |
| `compressLevel`    | `number` / `6`        | 仅用于 SPZ：v3 使用 gzip（常用范围 `0–9`），v4 使用 zstd（遵循 zstd 等级范围）。                                                                                |
| `paletteSize`      | `number` / `0`        | 省略或传 `0` 时，SOG 按 `colorError` 自动选取 SH 调色板容量。正整数使用固定容量的 Lloyd 聚类，并自动限制到输入点数及版本上限（v2 为 `65536`，v3 为 `262144`）。 |
| `colorError`       | `number` / `5`        | 自动模式下，加权 e-means 的 SH 颜色均方根误差目标，单位为 8 位色阶。数值越小越严格。非有限数和非正数均使用 `5`。                                                |
| `highPrecision`    | `boolean` / `false`   | 仅用于 ESZ：`false` 为低精度，`true` 为高精度布局。                                                                                                             |
| `shBits`           | 数组 / `[5, 4, 4, 4]` | 依次指定一到四阶 SH 的量化位数。只传三项时，第四项补 4。SPZ、USPZ 和低精度 ESZ 将每项限制到 1–8 位。高精度 ESZ 每阶固定按 RGB 11/10/11 位写出。                 |

自 `2.1.2` 起，SPZ v3/v4 的默认压缩等级统一为 `6`。`2.1.1` 中，v3 默认 `6`，v4 默认 `7`。需要沿用 `2.1.1` 的 SPZ v4 等级时，显式设置 `compressLevel: 7`。

SOG 输入支持 v1/v2/v3；输出默认保持 v2，通过 `version: 3` 启用 v3。v3 将旋转以 exp-map 编码存入独立 `quats.webp` 的 RGB 通道，使用平方根 opacity 编码（上限 `1.5625`）和 24 位 SH 标签。PLY、SOG v3 和 SPZ v4 支持 SH4。SOG v2、SPZ v3、USPZ、ESZ 输出最高 SH3，SPLAT 输出 SH0。SOG 省略 blind data、extras 和 comments 等可选信息。大于 1 的 opacity 写入 SOG v2 时截断到 1。

在 `Write` 任务的 `config` 中设置 `"colorError": 4`，可将目标设为 4 个色阶。达到版本上限时，实际误差可能高于目标。自动模式将 SH 特征、权重和标签分块常驻 GPU，每块遵守设备的单缓冲区和调度上限。GPU 后端上报的可用显存不足以容纳工作缓冲区，或实际分配失败时，回退到固定容量的 Lloyd 聚类，容量为点数向下取 2 的幂，最多 65536 项。

bundle 的 CPU 文件写出并发上限由 pipeline 根级 `cpuWorkers` 统一设置，旧 `parallelCounts` 不再生效。需要 GPU 的文件按顺序写出；单个 SOG 文件的 CPU 纹理编码仍使用共享线程池。

**目录覆盖：写出 bundle 时，已有输出目录会先被递归删除，再重新创建。请使用专用输出目录。** 程序会拒绝替换文件系统根目录、工作目录和配置文件所在目录。单文件输出会覆盖同名文件。

同一 LOD bundle 可以分别以 `highPrecision: false` 和 `true` 写到两个目录。写出不会消费或修改内存数据，也不会破坏 LOD 的 file/offset/count 区间。

### Modify

| 参数              | 类型 / 默认值                                                      | 说明                                                               |
| ----------------- | ------------------------------------------------------------------ | ------------------------------------------------------------------ |
| `input`、`output` | `string`，必填                                                     | 输入及输出资源键；输出是修改后输入的别名。                         |
| `modifyPaths`     | `string[]` / `[]`                                                  | 按输入块顺序应用 patch JSON；空字符串跳过该块。                    |
| `rgba`            | `[number, number, number, number]` / `{ r?, g?, b?, a? }` / 不修改 | 内部 RGBA 浮点值，仅写入有限且非负的通道；不钳制、不转换色彩空间。 |
| `maxShDegree`     | `number` / 不截断                                                  | 非负阶数上限。大于 4 时取 4，再按该上限截断现有 SH。               |

先读取 `rgba` 和 `maxShDegree`，再应用 patch 变换和删除，最后设置剩余点的 RGBA、截断 SH。`rgba` 支持四元素数组 `[r, g, b, a]` 或对象 `{ r?, g?, b?, a? }`，其他形状会被忽略。仅更新值为有限非负数的通道，忽略未知字段。提供的通道值若无法按数字读取（如字符串或 null），任务会报错。patch 文件使用以下结构。

```typescript
interface ModifyPatch {
    isRowMatrix?: boolean; // 默认 true；矩阵为 16 个数
    transform?: number[]; // 整个输入块的变换，默认单位矩阵
    deletedIndices?: number[]; // 字节位图，第 i 个点对应 byte[i >> 3] 的第 (i & 7) 位
    indicesTransform?: Array<{ indices: number[]; transform: number[] }>;
}
```

patch 中的索引相对于对应输入块。`deletedIndices` 是位图，不是待删除点的索引列表。

### Filter

按高斯中心或体素占用情况筛选普通 splat 资源。`input` 和 `output` 是资源键。结果按输入顺序保留完整高斯属性和 SH，可直接交给 `Write` 或 LOD 任务。

| `mode`           | 对应配置                                                                                  | 保留条件                                                                             |
| ---------------- | ----------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------ |
| `0` / `box`      | `box: { min: [x,y,z], max: [x,y,z] }`                                                     | 中心在轴对齐包围盒内，包含边界。                                                     |
| `1` / `sphere`   | `sphere: { center: [x,y,z], radius }`                                                     | 中心到球心的距离严格小于半径。                                                       |
| `2` / `cluster`  | `cluster?: { voxelResolution, opacityCutoff, minContribution }`，默认 `1, 0.999, 0.1`     | 取从原点附近最近占用体素出发的连通区，保留中心在区内或对其有足够贡献的高斯。         |
| `3` / `floaters` | `floaters?: { voxelResolution, opacityCutoff, minContribution }`，默认 `0.05, 0.1, 0.004` | 中心落入占用体素时直接保留，其他高斯至少要在一个占用体素中心达到 `minContribution`。 |

任务名固定为 `Filter`。TypeScript 接受 `FilterMode` 枚举值、数字、全小写名称或枚举成员名称（如 `Cluster`）。原生 JSON 解析忽略模式名称大小写。Box 或 Sphere 缺少所需字段时将输入透传到输出。Cluster 和 Floaters 的配置对象与各字段都可省略。

`voxelResolution` 为输入坐标单位下的体素边长，`opacityCutoff` 决定哪些体素被占用，`minContribution` 用于本次高斯贡献判断。处理器从输入及其祖先查找占用阈值相同的内存网格，优先使用边长相同的网格，其次使用最接近请求边长的更细网格。两种模式可以共享网格。命中更细的网格时，筛选按实际边长执行，占用边界或连通区可能与按请求边长重建的结果不同。读取同一组文件时，几何或透明度发生变化会重新建图。显式 Voxel 裁剪了输入范围或预过滤掉部分高斯时，完整输入会使用覆盖全部数据的网格。缓存未命中时，Filter 用当前输入自动建图。自动建图优先使用可用的 GPU。GPU 不可用或设备初始化失败时，自动切换到 CPU 建图。缓存命中后直接在 CPU 上筛选高斯。显式 Voxel 可提供碰撞清理与导航前的占用网格。只有显式 Voxel 写出碰撞文件。

按默认参数依次调用 Cluster 和 Floaters 会分别建图。如果前置 Voxel 已缓存覆盖完整输入的粗筛网格和主网格，这两个 Filter 可以分别复用对应的网格。可复用的稀疏网格留在 CPU 内存中，随本次原生进程结束统一释放。多个网格的内存用量会累加。

```json
[
    {
        "id": "scene",
        "type": "Filter",
        "config": {
            "input": "source",
            "output": "scene",
            "mode": "cluster",
            "cluster": { "voxelResolution": 0.1, "opacityCutoff": 0.5 }
        }
    },
    {
        "id": "clean",
        "type": "Filter",
        "config": {
            "input": "scene",
            "output": "clean",
            "mode": "floaters",
            "floaters": { "voxelResolution": 0.1, "opacityCutoff": 0.5 }
        }
    }
]
```

### Select

| 参数              | 类型           | 说明                                                                                         |
| ----------------- | -------------- | -------------------------------------------------------------------------------------------- |
| `input`、`output` | `string`，必填 | 复制为独立的单块 splat 资源。                                                                |
| `indices`         | `number[]`     | 与 `indicesPath` 恰好二选一。                                                                |
| `indicesPath`     | `string`       | `.json` 支持数组或 `{ "indices": [...] }`；其他文件按小端 uint32 读取，`.zst` 先 zstd 解压。 |

按索引顺序复制完整属性和 SH。索引 `[8,2,8,5]` 会输出四个点，第一个和第三个点都来自源点 8。JSON 索引按 uint32 读取，每个索引都必须小于源点数。二进制索引文件的字节数必须是 4 的倍数。空索引有效，空结果能否写出取决于目标格式。

### ReplaceAppend

| 参数                       | 类型             | 说明                               |
| -------------------------- | ---------------- | ---------------------------------- |
| `input`、`patch`、`output` | `string`，必填   | 原始资源、补丁资源和独立输出资源。 |
| `sourceIndices`            | `number[]`，必填 | 源点索引，可以为空。               |

源点数为 N、patch 点数为 M、索引数为 K 时，patch 前 K 个点按索引顺序替换对应源点，其余追加。索引重复时，最后一次替换生效。结果点数为 N+M−K，要求 K≤M。源和 patch 的 SH 阶数必须一致，输出使用独立存储。

### ExtractLodLevel

| 参数              | 类型           | 说明                                                      |
| ----------------- | -------------- | --------------------------------------------------------- |
| `input`、`output` | `string`，必填 | 当前 pipeline 中的 LOD bundle 和独立输出资源。            |
| `level`           | `number`，必填 | 从 `0` 开始的层级，必须小于 bundle 的层数，没有默认层级。 |

按 `tree` 顺序复制指定层的 file/offset/count 区间，保留重复引用，复制完整属性和独立 SH 存储。读取清单中的 `shDegree` 时最高取 4，各引用分块的实际 SH 阶数必须与该值一致。此任务不会从磁盘 `lod-meta.json` 恢复 bundle，也不会重新生成 LOD。

### SkeletonLod

生成用于加载预览的粗略 SH0 数据。

| 参数              | 类型 / 默认值      | 说明               |
| ----------------- | ------------------ | ------------------ |
| `input`、`output` | `string`，必填     | 输入及输出资源键。 |
| `ratio`           | `number` / `0.1`   | 目标保留比例。     |
| `counts`          | `number` / `85000` | 目标保留数量上限。 |

目标点数为 `min(ceil(输入点数 × ratio), counts)`。实际输出可能更少。对应 CLI 为 `lod:loading`。

### FlexLod

按外部评分选点，保留原始点属性。

| 参数              | 类型 / 默认值     | 说明                                                       |
| ----------------- | ----------------- | ---------------------------------------------------------- |
| `input`、`output` | `string`，必填    | 输入及输出资源键。                                         |
| `scorePath`       | `string`，必填    | 小端 float32 二进制文件，按输入点顺序提供至少一个评分/点。 |
| `ratio`           | `number` / `0.3`  | 目标保留比例。                                             |
| `counts`          | `number` / 不限制 | 与比例共同限制目标数量。                                   |
| `originalIndices` | `string` / 不写出 | 可选输出路径，保存保留点的原始索引，小端 uint32。          |

选择评分最高的 `min(ceil(输入点数 × ratio), counts)` 个点，评分相同时保持原顺序，最终结果按原始索引升序排列。对应 CLI 为 `lod:flex --score scores.bin`。

### AutoLod

融合高斯生成简化结果。

| 参数              | 类型 / 默认值                      | 说明                             |
| ----------------- | ---------------------------------- | -------------------------------- |
| `input`、`output` | `string`，必填                     | 输入及输出资源键。               |
| `ratio`           | `number` / `0.3`                   | 目标保留比例，通常为 `0–1`。     |
| `counts`          | `number` / 不限制                  | 与比例共同限制目标数量。         |
| `splitNormal`     | `None/X/Y/Z` 或 `0/1/2/3` / `None` | 分块参考轴；字符串不区分大小写。 |

目标点数为 `min(ceil(输入点数 × ratio), counts)`。当输入规模超过受 `memoryLimit` 约束的单块阈值（按内存预算自动取 `250,000–3,000,000` 点）时，`AutoLod` 会自动沿 `splitNormal` 分块、在预算内分别简化后再合并结果。小块停止条件和迭代上限可能使实际点数高于目标。对应 CLI 为 `lod:auto`。

### AutoChunkLod

生成含 `lod-meta.json` 的多级分块 bundle，随后使用 `Write` 写出。运行时接入见 [Chunk LOD](./chunk-lod.md)。

| 参数              | 类型 / 默认值                      | 说明                                                         |
| ----------------- | ---------------------------------- | ------------------------------------------------------------ |
| `input`、`output` | `string`，必填                     | 输入及 bundle 输出资源键。                                   |
| `type`            | `string`，必填                     | chunk 文件格式，推荐 `esz`。                                 |
| `maxChunkCounts`  | `number` / `400000`                | 控制初始分块点数规模，必须大于 0；合并后的层级文件可能更大。 |
| `splitNormal`     | `None/X/Y/Z` 或 `0/1/2/3` / `None` | 分块参考轴。                                                 |
| `levels`          | `ChunkLevel[]` / 下列配置          | 自定义数组会替换整个默认数组。                               |

```json
[
    { "precision": 1.0, "scaleBoost": 1 },
    { "precision": 0.5, "scaleBoost": 1 },
    { "precision": 0.25, "scaleBoost": 1 },
    { "precision": 0.05, "scaleBoost": 1.01, "merged": true, "permanent": true },
    { "precision": 0.01, "scaleBoost": 1.02, "merged": true, "permanent": true }
]
```

| 层级字段     | 默认值  | 说明                                                                          |
| ------------ | ------- | ----------------------------------------------------------------------------- |
| `precision`  | 必填    | 相对于原始数据的目标保留比例；第 0 级保留原始数据，应设为 `1`，后续逐级降低。 |
| `scaleBoost` | `1`     | 简化后高斯尺度放大系数，用于缓解低精度层级的空洞。                            |
| `merged`     | `false` | 将该级尚未安排输出的分块合并为文件，并保留区间顺序。                          |
| `permanent`  | `false` | 将该级引用的文件加入 `permanentFiles`，供运行时常驻加载。                     |

自定义 `levels` 时，省略 `merged` / `permanent` 表示 `false`；不会继承默认数组最后两级的 `true`。同一 pipeline 对同源数据生成 Voxel 后，LOD 元数据会自动写入相对 `voxels` 路径，支持 Voxel 在 LOD 写出前或后执行。

### Split

仅分块，不生成多级 LOD，也不生成 `lod-meta.json`。输出 bundle 包含 `block_0.<type>` 等文件，由 `Write` 写入目录。

JavaScript / TypeScript 接口使用 `Split`；原生 C++ pipeline 解析层兼容旧名称 `SplitSplatTask`。

| 参数              | 类型 / 默认值                      | 说明                           |
| ----------------- | ---------------------------------- | ------------------------------ |
| `input`、`output` | `string`，必填                     | 输入及 bundle 输出资源键。     |
| `type`            | `string`，必填                     | 分块文件格式，推荐 `esz`。     |
| `maxChunkCounts`  | `number` / `400000`                | 控制分块点数规模，必须大于 0。 |
| `splitNormal`     | `None/X/Y/Z` 或 `0/1/2/3` / `None` | 分块参考轴。                   |

### Voxel

从 splat 资源直接生成体素目录，无需后续 `Write`。文件格式见 [物理碰撞](./physics-collision.md)。

| 参数                | 类型 / 默认值                                | 说明                                                                                        |
| ------------------- | -------------------------------------------- | ------------------------------------------------------------------------------------------- |
| `input`             | `string`，必填                               | 输入 splat 资源键。                                                                         |
| `output`            | `string`，必填                               | 体素输出目录。                                                                              |
| `voxelResolution`   | `number` / `0.05`                            | 体素边长，必须为有限正数，与输入坐标使用相同单位。                                          |
| `opacityCutoff`     | `number` / `0.1`                             | 占用阈值，范围 `0–1`；提高可剔除更多低密度区域。                                            |
| `backend`           | `gpu \| cpu` / `gpu`                         | 计算后端，回退规则见下文。                                                                  |
| `box`               | `{ minCorner: [x,y,z], maxCorner: [x,y,z] }` | 默认 `[-100,-100,-100]` 到 `[100,100,100]`，限制生成范围。                                  |
| `filterCluster`     | `boolean \| object` / `true`                 | 预先筛选主要连通区域；`false` 禁用，对象参数见下表。                                        |
| `autoDenseBox`      | `boolean \| object` / `true`                 | 尺度离群值导致范围膨胀时，尝试收紧生成范围。                                                |
| `compression`       | `none \| gzip \| zstd` / `none`              | 二进制压缩方式，对应 `.bin`、`.bin.gz`、`.bin.zst`。                                        |
| `nodeEncoding`      | `raw \| compact` / `raw`                     | 八叉树节点编码；compact 需要先解码为运行时节点布局。                                        |
| `collisionMesh`     | `boolean \| smooth \| faces` / `false`       | `true` 等同 `smooth`；`faces` 输出体素表面，`smooth` 使用 marching cubes 并合并共面三角形。 |
| `floorFill`         | `boolean` / `false`                          | 从网格底部向上填充至地面。                                                                  |
| `floorFillDilation` | `number` / `0`                               | 地面填充的水平膨胀距离，非负，与 `floorFill` 配合。                                         |
| `navExteriorRadius` | `number` / `0`                               | 外部填充的膨胀距离，非负；需要 `navSeed`。                                                  |
| `navSeed`           | `{ x, y, z }` / 不设置                       | 场景坐标中的导航种子点，供外部填充与胶囊体导航使用。                                        |
| `navCapsule`        | `{ height, radius }` / 不设置                | 胶囊体导航尺寸；`height > 0` 且设置 `navSeed` 时启用，`radius` 非负。                       |

默认优先使用 GPU。每个 Voxel 任务在获取后端时初始化或复用本次 pipeline 的 GPU 设备；设备不满足[环境要求](#环境需求)或初始化失败时，记录警告并为整个任务选择 CPU，随后聚类过滤、主生成和导航均使用 CPU。设置 `backend: "cpu"` 时不尝试初始化 GPU。后端一旦选定，计算过程中不再切换；GPU 计算错误直接返回，空结果也不会触发 CPU 重算。参数、文件无效及 CPU 处理失败仍会报错。线程数由进程级共享线程池管理，旧 `cpuWorkerCount` 不再生效。

`filterCluster` 对象参数：

| 字段              | 默认值                 | 说明                                                                                           |
| ----------------- | ---------------------- | ---------------------------------------------------------------------------------------------- |
| `voxelResolution` | `1`                    | 预过滤网格的体素边长。                                                                         |
| `opacityCutoff`   | `0.999`                | 预过滤占用阈值。                                                                               |
| `minContribution` | `0.1`                  | 高斯对所选连通区域的最小贡献阈值。                                                             |
| `seed`            | `{ x: 0, y: 0, z: 0 }` | 连通区域种子点。未显式设置且保留点数过少时，自动尝试其他较大的连通区域；显式种子不触发该搜索。 |

`autoDenseBox` 对象参数：

| 字段                     | 默认值 | 说明                                             |
| ------------------------ | ------ | ------------------------------------------------ |
| `targetCenterKeepRatio`  | `0.98` | 估计密集范围时的目标中心点保留比例。             |
| `minimumCenterKeepRatio` | `0.95` | 收紧范围至少应保留的中心点比例，否则保留原范围。 |
| `minimumAxisInflation`   | `1.5`  | 高斯范围相对于中心点范围的轴向膨胀阈值。         |
| `minimumVolumeInflation` | `4`    | 对应体积膨胀阈值；任一膨胀阈值达到时才尝试收紧。 |

网格或八叉树索引超出容量时，生成器可能自动增大体素边长后重试；实际尺寸以 `voxel-meta.json.voxelResolution` 为准。`Voxel` 创建目录并覆盖同名输出，但不会清空整个目录；切换压缩方式后应按元数据 `files` 加载当前文件。没有生成三角形时不会写出 `collision.glb`。

## Pipeline 示例

### 合并与修改

```json
{
    "version": 2,
    "tasks": [
        { "id": "read", "type": "Read", "config": { "inputs": ["a.ply", "b.ply"], "output": "source" } },
        {
            "id": "modify",
            "type": "Modify",
            "config": { "input": "source", "output": "source", "modifyPaths": ["a.json", "b.json"] }
        },
        {
            "id": "write",
            "type": "Write",
            "config": { "input": "source", "output": "combined.esz" },
            "release": ["source"]
        }
    ]
}
```

### 共享 LOD、交互数据与体素

先保留源数据，再创建 LOD bundle。提取第 3 级后仅修改其副本；低精度和高精度 LOD 共用同一 bundle。最后生成体素，两个 LOD 目录的元数据都会关联该体素输出。

```json
{
    "version": 2,
    "tasks": [
        { "id": "read", "type": "Read", "config": { "inputs": ["input.ply"], "output": "source" } },
        { "id": "lod", "type": "AutoChunkLod", "config": { "input": "source", "output": "lod", "type": "esz" } },
        {
            "id": "extract",
            "type": "ExtractLodLevel",
            "config": { "input": "lod", "output": "interaction", "level": 3 }
        },
        {
            "id": "modify",
            "type": "Modify",
            "config": { "input": "interaction", "output": "interaction", "rgba": [0, 0, 0, 1], "maxShDegree": 0 }
        },
        {
            "id": "interaction",
            "type": "Write",
            "config": { "input": "interaction", "output": "interaction.esz" },
            "release": ["interaction"]
        },
        { "id": "low", "type": "Write", "config": { "input": "lod", "output": "lod-low", "highPrecision": false } },
        {
            "id": "high",
            "type": "Write",
            "config": { "input": "lod", "output": "lod-high", "highPrecision": true },
            "release": ["lod"]
        },
        {
            "id": "voxel",
            "type": "Voxel",
            "config": {
                "input": "source",
                "output": "voxel-output",
                "backend": "cpu",
                "voxelResolution": 0.05,
                "compression": "gzip",
                "nodeEncoding": "raw",
                "collisionMesh": "smooth"
            },
            "release": ["source"]
        }
    ]
}
```

### 选择与替换

```json
{
    "version": 2,
    "tasks": [
        { "id": "read", "type": "Read", "config": { "inputs": ["input.ply"], "output": "source" } },
        { "id": "select", "type": "Select", "config": { "input": "source", "output": "patch", "indices": [0] } },
        { "id": "modify", "type": "Modify", "config": { "input": "patch", "output": "patch", "rgba": [0, 0, 0, 1] } },
        {
            "id": "replace",
            "type": "ReplaceAppend",
            "config": { "input": "source", "patch": "patch", "output": "result", "sourceIndices": [0] },
            "release": ["source", "patch"]
        },
        {
            "id": "write",
            "type": "Write",
            "config": { "input": "result", "output": "result.esz" },
            "release": ["result"]
        }
    ]
}
```

该示例要求输入至少包含一个点。`ReplaceAppend` 不接受 SH 阶数不同的补丁，因此修改补丁时没有截断 SH。

## JavaScript 接口

```javascript
import { run, PipelineError } from '@manycore/aholo-splat-transform';

const controller = new AbortController();
// 由调用方在需要取消时执行 controller.abort()。
try {
    await run(
        {
            version: 2,
            tasks: [
                { id: 'read', type: 'Read', config: { inputs: ['input.ply'], output: 'source' } },
                { id: 'write', type: 'Write', config: { input: 'source', output: 'output.esz' }, release: ['source'] },
            ],
        },
        { cwd: process.cwd(), signal: controller.signal },
    );
} catch (error) {
    if (error instanceof PipelineError) {
        console.error('Pipeline failed:', error.exitCode, error.signal);
    } else if (error instanceof Error && error.name === 'AbortError') {
        console.error('Pipeline cancelled');
    }
    throw error;
}
```

`run()` 返回 `Promise<void>`。`enumerateAdapters({ cwd, signal })` 返回 `DeviceInfo[]`，包含 `index`、`name`、数值枚举 `api`、原始数值 `apiVersion`、`vendorId`、`deviceId` 和 `uuid`。`index` 从 `0` 开始跨 API 连续分配；同一硬件经不同 API 暴露时保留独立下标，下标只对应当前枚举顺序。当前支持 `ApiType.Vulkan = 0` 与 `ApiType.D3D12 = 1`（仅 Windows），与原生枚举一致；Windows 枚举优先返回 D3D12 设备再返回 Vulkan 设备，且单后端枚举失败不会影响另一后端。`apiVersion` 保留设备报告的 API 版本编码（Vulkan 为 `apiVersion`，D3D12 为 `D3D_FEATURE_LEVEL`），由 JS 根据 `api` 解析；`list:gpu` 显示 API 名称和解析后的版本。原 `backend` 字符串字段改为 `api`，`apiVersion` 仍为原始数值。

`PipelineError` 表示子进程以非零状态或信号退出；启动失败和 `AbortSignal` 取消也可能以普通 Error / AbortError 拒绝。SIGINT、SIGTERM 会转发给子进程。可使用 `resolveExecutable()` 查询原生程序路径，或通过 `SPLAT_TRANSFORM_EXECUTABLE` 指定本地可执行文件的绝对路径。安装缺少平台程序时，确认 npm optional dependencies 未被禁用。

包导出运行时枚举 `ApiType`、`FilterMode` 和类型 `DeviceInfo`、`PipelineConfig`、`PipelineTask`、`TaskType`、`RunOptions`，以及 `FilterConfig`、`ModifyConfig`、`SelectConfig`、`ReplaceAppendConfig`、`ExtractLodLevelConfig`、`VoxelConfig`。`PipelineTask.config` 仍为 `Record<string, unknown>`，完整参数以上文为准。

## 迁移与资源建议

### 从 pipeline V1 迁移到 V2

1. 将顶层 `version` 改为 `2`。如果旧脚本依赖启动目录，同时设置 `"base": "workDir"`，现有相对路径会继续指向原来的文件。
2. 要让配置可以从任意目录启动，省略 `base` 或设置 `"base": "pipelineDir"`，并将相对路径改为从配置文件所在目录出发。例如，原先从项目根目录启动 `jobs/pipeline.json`，读取 `data/a.ply`。迁移后应写成 `../data/a.ply`。需要继续写到启动目录的单个输出可写成 `${workDir}/out/a.ply`。
3. 使用标准输入或 `run()` 的调用者可以只改版本号。需要按某个目录处理时，在那里启动进程，或传入 `run(config, { cwd })`。

遇到 `1`、`2` 以外的整数版本号时，程序向 stderr 输出一行警告，然后按 V2 继续。

### JavaScript API 与资源

npm 包 2.0 移除了 `SplatData`、`injectCustomTask` 和深层模块导入等内存处理接口。数据保留在原生子进程中，通过 CLI 或 `run()` 执行 V2 pipeline。

- 生成 `chunk-lod` 推荐使用 `esz`：pipeline 设置 `type: "esz"`，CLI 使用 `--type esz`。
- SOG 的 Lloyd 聚类按可用显存和设备限制自动分批，缓存可容纳的输入，其余输入分批传输。传输暂存和驱动分配也占用内存，显存不足以容纳聚类中心和一个批次时会报错。相同数据多次 SOG 导出可能因随机聚类而不同。
- Voxel 在单个任务内复用过滤、生成和导航所需的工作缓冲，任务结束后释放。网格规模较大时会按设备的存储和调度限制分块处理；选择更大的体素边长可减少网格规模。
- 超大场景（如 1 亿以上高斯）会在 `memoryLimit` 预算内自动将冷数据页溢写到 L2 磁盘缓存。在系统临时分区较小的机器上处理超大数据集时，应将 `cacheDir` 指向空间充足的本地高速 SSD/NVMe 目录；在大内存机器上也可将 `memoryLimit` 设为 `0` 以启用纯内存模式。pipeline 的反向活跃度分析会自动降级并释放不再使用的中间资源键，同时仍支持显式 `release`（`release` 删除的是 pipeline 资源键，仍被其他键共享的数据会继续保留）。此外可按需用 `cpuWorkers` 控制 CPU 并发，并按场景调整分块规模和体素尺寸。
- CPU 和 GPU 体素在阈值附近可能产生不同占用结果。设备初始化失败时选择 CPU，可在没有可用 GPU 的环境中继续生成，但不保证两种后端逐位一致。
