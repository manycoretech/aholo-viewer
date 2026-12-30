import fs from 'node:fs';
import path from 'node:path';

export const QUANTITY_RELATIVE_TOLERANCE = 0.01;
export const QUANTITY_ABSOLUTE_TOLERANCE = 1;
// Native bounds differ across platforms; macOS bear forwardBox differed by about 1.06e-5.
export const BOUNDS_RELATIVE_TOLERANCE = 1e-4;
export const BOUNDS_ABSOLUTE_TOLERANCE = 1e-4;
// Matches PLY_BUFFER_SIZE in src/io/ply.cpp so the roundtrip exercises multi-batch streaming.
export const PLY_STREAMING_MIN_BYTES = 64 * 1024 * 1024;

function readText(file) {
    if (!fs.existsSync(file)) {
        throw new Error(`Missing file: ${file}`);
    }
    return fs.readFileSync(file, 'utf8');
}

function readJson(file) {
    return JSON.parse(readText(file));
}

function listFiles(target) {
    const stats = fs.statSync(target);
    if (stats.isFile()) {
        return [target];
    }
    if (!stats.isDirectory()) {
        throw new Error(`Expected a file or directory: ${target}`);
    }
    return fs.readdirSync(target, { withFileTypes: true }).flatMap(entry => listFiles(path.join(target, entry.name)));
}

function assertEqual(label, actual, expected) {
    if (actual !== expected) {
        throw new Error(`${label} changed: expected ${expected}, got ${actual}`);
    }
}

function assertArrayEqual(label, actual, expected) {
    if (actual.length !== expected.length) {
        throw new Error(`${label} length changed: expected ${expected.length}, got ${actual.length}`);
    }
    for (let index = 0; index < expected.length; index += 1) {
        assertEqual(`${label}[${index}]`, actual[index], expected[index]);
    }
}

export function assertWithinTolerance(
    label,
    actual,
    expected,
    absoluteTolerance = QUANTITY_ABSOLUTE_TOLERANCE,
    relativeTolerance = QUANTITY_RELATIVE_TOLERANCE,
) {
    if (!Number.isFinite(actual) || !Number.isFinite(expected)) {
        throw new Error(`${label} should contain finite numbers: expected ${expected}, got ${actual}`);
    }

    const delta = Math.abs(actual - expected);
    const allowed = Math.max(absoluteTolerance, Math.abs(expected) * relativeTolerance);
    const roundingEpsilon = Number.EPSILON * Math.max(1, Math.abs(actual), Math.abs(expected)) * 4;

    if (delta - allowed > roundingEpsilon) {
        throw new Error(
            `${label} changed beyond tolerance: expected ${expected}, got ${actual} (delta ${delta}, allowed ${allowed})`,
        );
    }
}

function assertDeepEqual(label, actual, expected, jsonPath = '$', leafComparator = null) {
    if (Object.is(actual, expected)) {
        return;
    }

    if (typeof actual !== typeof expected) {
        throw new Error(`${label} mismatch at ${jsonPath}: expected type ${typeof expected}, got ${typeof actual}`);
    }

    if (actual === null || expected === null || typeof actual !== 'object') {
        if (leafComparator && leafComparator(label, actual, expected, jsonPath)) {
            return;
        }
        throw new Error(
            `${label} mismatch at ${jsonPath}: expected ${JSON.stringify(expected)}, got ${JSON.stringify(actual)}`,
        );
    }

    if (Array.isArray(actual) || Array.isArray(expected)) {
        if (!Array.isArray(actual) || !Array.isArray(expected)) {
            throw new Error(`${label} mismatch at ${jsonPath}: expected array shape changed.`);
        }
        assertEqual(`${label} array length at ${jsonPath}`, actual.length, expected.length);
        for (let index = 0; index < expected.length; index += 1) {
            assertDeepEqual(label, actual[index], expected[index], `${jsonPath}[${index}]`, leafComparator);
        }
        return;
    }

    const actualKeys = Object.keys(actual).sort();
    const expectedKeys = Object.keys(expected).sort();
    assertArrayEqual(`${label} object keys at ${jsonPath}`, actualKeys, expectedKeys);

    for (const key of expectedKeys) {
        assertDeepEqual(label, actual[key], expected[key], `${jsonPath}.${key}`, leafComparator);
    }
}

function normalizeLodMeta(meta) {
    if (!Array.isArray(meta?.permanentFiles)) {
        return meta;
    }
    // Permanent file membership is unordered; preserve duplicates for comparison.
    return {
        ...meta,
        permanentFiles: [...meta.permanentFiles].sort((left, right) => left - right),
    };
}

export function assertLodMetaMatchesBaseline(label, actual, expected) {
    const lodQuantityPath = /^\$\.tree\[\d+\]\.lods\[\d+\]\.(count|offset)$/;
    const boundsPath = /^\$\.(?:forwardBox|tree\[\d+\]\.bound)\.(?:min|max)\[[0-2]\]$/;
    const current = normalizeLodMeta(actual);
    const baseline = normalizeLodMeta(expected);

    assertDeepEqual(label, current, baseline, '$', (leafLabel, actualValue, expectedValue, jsonPath) => {
        if (boundsPath.test(jsonPath)) {
            assertWithinTolerance(
                `${leafLabel} coordinate at ${jsonPath}`,
                actualValue,
                expectedValue,
                BOUNDS_ABSOLUTE_TOLERANCE,
                BOUNDS_RELATIVE_TOLERANCE,
            );
            return true;
        }

        const match = jsonPath.match(lodQuantityPath);
        if (!match || (match[1] === 'offset' && expectedValue === 0)) {
            return false;
        }

        assertWithinTolerance(`${leafLabel} quantity at ${jsonPath}`, actualValue, expectedValue);
        return true;
    });
}

function assertExpectedKind(label, target, kind) {
    const stats = fs.statSync(target);
    if (kind === 'file' && !stats.isFile()) {
        throw new Error(`${label} should be a file: ${target}`);
    }
    if (kind === 'directory' && !stats.isDirectory()) {
        throw new Error(`${label} should be a directory: ${target}`);
    }
}

function assertNonEmptyFiles(label, files) {
    const emptyFile = files.find(file => fs.statSync(file).size <= 0);
    if (emptyFile) {
        throw new Error(`${label} produced an empty output file: ${emptyFile}`);
    }
}

export function validateLodMetaRanges(label, meta) {
    const rangesByFile = new Map();

    for (const block of meta.tree) {
        for (const lod of block.lods) {
            const ranges = rangesByFile.get(lod.file) || new Map();
            ranges.set(`${lod.offset}:${lod.count}`, { offset: lod.offset, count: lod.count });
            rangesByFile.set(lod.file, ranges);
        }
    }

    for (const [fileIndex, uniqueRanges] of rangesByFile) {
        const ranges = [...uniqueRanges.values()].sort((left, right) => left.offset - right.offset);
        let expectedOffset = 0;

        for (const range of ranges) {
            if (range.offset !== expectedOffset) {
                throw new Error(
                    `${label} meta file ${fileIndex} has a gap or overlap at offset ${range.offset}; expected ${expectedOffset}`,
                );
            }
            expectedOffset += range.count;
        }
    }
}

function validateBounds(label, bounds) {
    for (const side of ['min', 'max']) {
        if (!Array.isArray(bounds?.[side]) || bounds[side].length !== 3 || !bounds[side].every(Number.isFinite)) {
            throw new Error(`${label}.${side} should contain three finite coordinates.`);
        }
    }

    for (let axis = 0; axis < 3; axis += 1) {
        if (bounds.min[axis] > bounds.max[axis]) {
            throw new Error(`${label} has inverted bounds on axis ${axis}.`);
        }
    }
}

export function validateLodMeta(label, outputDir, meta) {
    assertEqual(`${label} meta magicCode`, meta.magicCode, 2500660);
    assertEqual(`${label} meta type`, meta.type, 'lod-splat');
    assertEqual(`${label} meta version`, meta.version, '1.0');
    validateBounds(`${label} meta forwardBox`, meta.forwardBox);

    if (!Array.isArray(meta.files)) {
        throw new Error(`${label} meta files should be an array.`);
    }
    if (!Array.isArray(meta.tree)) {
        throw new Error(`${label} meta tree should be an array.`);
    }

    assertEqual(`${label} meta files unique count`, new Set(meta.files).size, meta.files.length);

    for (const file of meta.files) {
        if (!fs.existsSync(path.join(outputDir, file))) {
            throw new Error(`${label} meta references missing chunk file: ${file}`);
        }
    }

    for (const [blockIndex, block] of meta.tree.entries()) {
        validateBounds(`${label} meta tree[${blockIndex}].bound`, block.bound);

        if (!Array.isArray(block.lods)) {
            throw new Error(`${label} meta tree[${blockIndex}].lods should be an array.`);
        }

        assertEqual(`${label} meta tree[${blockIndex}].lod count`, block.lods.length, meta.levels);

        for (const [levelIndex, lod] of block.lods.entries()) {
            if (!Number.isInteger(lod.file) || lod.file < 0 || lod.file >= meta.files.length) {
                throw new Error(
                    `${label} meta tree[${blockIndex}].lods[${levelIndex}] references invalid file index: ${lod.file}`,
                );
            }
            if (!Number.isInteger(lod.offset) || lod.offset < 0) {
                throw new Error(
                    `${label} meta tree[${blockIndex}].lods[${levelIndex}] has invalid offset: ${lod.offset}`,
                );
            }
            if (!Number.isInteger(lod.count) || lod.count <= 0) {
                throw new Error(
                    `${label} meta tree[${blockIndex}].lods[${levelIndex}] has invalid count: ${lod.count}`,
                );
            }
        }
    }

    validateLodMetaRanges(label, meta);
}

function normalizePathToken(value) {
    const normalized = value.replace(/\\/g, '/').replace(/^"|"$/g, '');
    return normalized.split('/').at(-1);
}

function normalizeLineEndings(text) {
    return text.replace(/\r\n/g, '\n');
}

function parsePercent(value, label) {
    const normalized = value.trim();
    if (!/^-?(?:\d+(?:\.\d*)?|\.\d+)%$/.test(normalized)) {
        throw new Error(`${label} is not a percentage: ${value}`);
    }
    return Number(normalized.slice(0, -1));
}

export function parseReadLog(log) {
    const text = normalizeLineEndings(log);
    const readMatch = text.match(/counts:\s*(\d+),\s*SH:\s*(\d+)/);
    if (!readMatch) {
        throw new Error('Read log is missing counts/SH line.');
    }
    return {
        count: Number(readMatch[1]),
        sh: Number(readMatch[2]),
    };
}

export function normalizeAutoLog(log) {
    const text = normalizeLineEndings(log);
    const readMatch = text.match(/counts:\s*(\d+),\s*SH:\s*(\d+)/);
    const expectedMatch = text.match(/expected ->\s*(\d+)\(([^)]+)\)\s*\|\s*ratio=([^\s]+)\s+counts=([^\s]+)/);
    const resultMatch = text.match(/result ->\s*(\d+)\(([^)]+)\)/);
    const writeMatch = text.match(/writing splat -> file=("[^"]+"|\S+)\s+count=(\d+)\s+SH=(\d+)/);

    if (!readMatch || !expectedMatch || !resultMatch || !writeMatch) {
        throw new Error('lod:auto log is missing one of read/expected/result/write lines.');
    }

    return {
        kind: 'auto',
        read: {
            count: Number(readMatch[1]),
            sh: Number(readMatch[2]),
        },
        expected: {
            count: Number(expectedMatch[1]),
            percent: expectedMatch[2].trim(),
            ratio: expectedMatch[3],
            counts: expectedMatch[4],
        },
        result: {
            count: Number(resultMatch[1]),
            percent: parsePercent(resultMatch[2], 'lod:auto result percent'),
        },
        write: {
            file: normalizePathToken(writeMatch[1]),
            count: Number(writeMatch[2]),
            sh: Number(writeMatch[3]),
        },
    };
}

export function normalizeAutoChunkLog(log) {
    const text = normalizeLineEndings(log);
    const readMatch = text.match(/counts:\s*(\d+),\s*SH:\s*(\d+)/);
    const totalMatch = text.match(/Total blocks:\s*(\d+),\s*files:\s*(\d+)/);
    const bundleMatches = [...text.matchAll(/writing bundle(?: done)? -> .* files=(\d+)/g)];
    const levelMatches = [...text.matchAll(/Level\s+(\d+)\s*\(([^)]*)\):\s*(\d+)\s*\(([^)]*)\)/g)];
    const writtenFileMatches = [...text.matchAll(/^\[Task:Write#[^\]]+\] - (.+) \((\d+)\/(\d+)\)$/gm)];

    if (
        !readMatch ||
        !totalMatch ||
        bundleMatches.length === 0 ||
        levelMatches.length === 0 ||
        writtenFileMatches.length === 0
    ) {
        throw new Error('lod:auto-chunk log is missing one of read/total/level/bundle/write-file lines.');
    }

    return {
        kind: 'auto-chunk',
        read: {
            count: Number(readMatch[1]),
            sh: Number(readMatch[2]),
        },
        total: {
            blocks: Number(totalMatch[1]),
            chunkFiles: Number(totalMatch[2]),
        },
        levels: levelMatches.map(match => ({
            level: Number(match[1]),
            target: match[2].trim(),
            count: Number(match[3]),
            actual: parsePercent(match[4], `lod:auto-chunk level ${match[1]} actual percent`),
        })),
        bundle: {
            files: Number(bundleMatches.at(-1)[1]),
        },
        writes: writtenFileMatches.map(match => ({
            file: normalizePathToken(match[1].trim()),
            current: Number(match[2]),
            total: Number(match[3]),
        })),
    };
}

export function normalizeSplitLog(log) {
    const text = normalizeLineEndings(log);
    const readMatch = text.match(/counts:\s*(\d+),\s*SH:\s*(\d+)/);
    const precisionMatch = text.match(/block precision ->\s*(\d+)/);
    const bundleMatches = [...text.matchAll(/writing bundle(?: done)? -> .* files=(\d+)/g)];
    const writtenFileMatches = [...text.matchAll(/^\[Task:Write#[^\]]+\] - (.+) \((\d+)\/(\d+)\)$/gm)];

    if (!readMatch || !precisionMatch || bundleMatches.length === 0 || writtenFileMatches.length === 0) {
        throw new Error('split log is missing one of read/precision/bundle/write-file lines.');
    }

    return {
        kind: 'split',
        read: {
            count: Number(readMatch[1]),
            sh: Number(readMatch[2]),
        },
        blockPrecision: Number(precisionMatch[1]),
        bundle: {
            files: Number(bundleMatches.at(-1)[1]),
        },
        writes: writtenFileMatches.map(match => ({
            file: normalizePathToken(match[1].trim()),
            current: Number(match[2]),
            total: Number(match[3]),
        })),
    };
}

export function normalizeLog(log, kind) {
    if (kind === 'auto') {
        return normalizeAutoLog(log);
    }
    if (kind === 'auto-chunk') {
        return normalizeAutoChunkLog(log);
    }
    if (kind === 'split') {
        return normalizeSplitLog(log);
    }
    throw new Error(`Unknown log kind: ${kind}`);
}

function roundedPercent(part, whole) {
    if (whole <= 0) {
        throw new Error(`Cannot calculate a percentage with denominator ${whole}.`);
    }
    return Number(((part / whole) * 100).toFixed(2));
}

function compareCodePointOrder(left, right) {
    return left < right ? -1 : left > right ? 1 : 0;
}

function assertBundleWritesConsistency(label, log) {
    if (!Array.isArray(log.writes)) {
        throw new Error(`${label} writes should be an array.`);
    }
    assertEqual(`${label} write count`, log.writes.length, log.bundle?.files);

    for (const [index, entry] of log.writes.entries()) {
        if (
            !entry ||
            typeof entry !== 'object' ||
            Array.isArray(entry) ||
            typeof entry.file !== 'string' ||
            entry.file.length === 0
        ) {
            throw new Error(`${label} write[${index}] file must be a non-empty string.`);
        }
        assertEqual(`${label} write[${index}] current`, entry.current, index + 1);
        assertEqual(`${label} write[${index}] total`, entry.total, log.bundle.files);
    }

    const writtenFiles = new Set(log.writes.map(entry => entry.file));
    assertEqual(`${label} unique write count`, writtenFiles.size, log.bundle.files);
    return writtenFiles;
}

function normalizeBundleWrites(log) {
    if ((log?.kind !== 'auto-chunk' && log?.kind !== 'split') || !Array.isArray(log.writes)) {
        return log;
    }
    // Bundle files are written concurrently in LPT order; preserve duplicates for comparison.
    return {
        ...log,
        writes: [...log.writes]
            .sort((left, right) => compareCodePointOrder(left.file, right.file))
            .map((entry, index) => ({
                ...entry,
                file: entry.file,
                current: index + 1,
                total: log.bundle.files,
            })),
    };
}

export function assertNormalizedLogConsistency(label, log) {
    if (log.kind === 'auto') {
        assertEqual(`${label} result/write count`, log.result.count, log.write.count);
        assertEqual(
            `${label} result percent`,
            log.result.percent,
            roundedPercent(log.result.count, log.expected.count),
        );
        return;
    }

    if (log.kind === 'auto-chunk') {
        for (const [index, level] of log.levels.entries()) {
            assertEqual(
                `${label} level ${index} actual percent`,
                level.actual,
                roundedPercent(level.count, log.read.count),
            );
        }
        assertBundleWritesConsistency(label, log);
        return;
    }

    if (log.kind === 'split') {
        const writtenFiles = assertBundleWritesConsistency(label, log);
        for (let index = 0; index < log.bundle.files; index += 1) {
            const expectedFile = `block_${index}.spz`;
            if (!writtenFiles.has(expectedFile)) {
                throw new Error(`${label} is missing expected block file: ${expectedFile}`);
            }
        }
        return;
    }

    throw new Error(`Unknown normalized log kind: ${log.kind}`);
}

export function assertNormalizedLogMatchesBaseline(label, current, baseline) {
    assertNormalizedLogConsistency(`${label} current`, current);
    assertNormalizedLogConsistency(`${label} baseline`, baseline);

    const normalizedCurrent = normalizeBundleWrites(current);
    const normalizedBaseline = normalizeBundleWrites(baseline);

    assertDeepEqual(label, normalizedCurrent, normalizedBaseline, '$', (leafLabel, actual, expected, jsonPath) => {
        const isAutoCount =
            normalizedCurrent.kind === 'auto' && (jsonPath === '$.result.count' || jsonPath === '$.write.count');
        const isAutoPercent = normalizedCurrent.kind === 'auto' && jsonPath === '$.result.percent';
        const isChunkCount = normalizedCurrent.kind === 'auto-chunk' && /^\$\.levels\[\d+\]\.count$/.test(jsonPath);
        const isChunkPercent = normalizedCurrent.kind === 'auto-chunk' && /^\$\.levels\[\d+\]\.actual$/.test(jsonPath);

        if (isAutoCount || isChunkCount) {
            assertWithinTolerance(`${leafLabel} quantity at ${jsonPath}`, actual, expected);
            return true;
        }

        if (isAutoPercent || isChunkPercent) {
            // Consistency checks bind this rounded percentage to its count.
            // Comparing it independently would shrink count tolerance at rounding boundaries.
            return true;
        }

        return false;
    });
}

export function assertAutoChunkLogMatchesMeta(label, log, meta) {
    assertEqual(`${label} input count`, log.read.count, meta.counts);
    assertEqual(`${label} block count`, log.total.blocks, meta.tree.length);
    assertEqual(`${label} chunk file count`, log.total.chunkFiles, meta.files.length);
    assertEqual(`${label} level count`, log.levels.length, meta.levels);
    assertEqual(`${label} full-resolution count`, log.levels[0].count, meta.counts);

    for (const [levelIndex, level] of log.levels.entries()) {
        const metaCount = meta.tree.reduce((sum, block) => sum + block.lods[levelIndex].count, 0);
        assertEqual(`${label} level ${levelIndex} count`, level.count, metaCount);
    }
}

export function assertSplitLogMatchesMeta(label, log, meta) {
    assertEqual(`${label} input count`, log.read.count, meta.counts);
    assertEqual(`${label} block file count`, log.bundle.files, meta.tree.length);
}

const MISSING_VULKAN_ERROR =
    /ErrorIncompatibleDriver|ErrorInitializationFailed|Vulkan 1\.2 or newer is required|vulkan-1\.dll|libvulkan|Cannot load/i;
const GPU_DEVICE_BANNER_PATTERN = /(?:D3D12|Vulkan) device:/;
const GPU_TASK_BANNER_PATTERN = /\[Task:GPU\]/;
const GPU_FALLBACK_WARNING_PATTERN = /GPU LOD unavailable|falling back to CPU|GPU initialization failed/;
const MESA_SOFTWARE_DEVICE_PATTERN = /\b(?:llvmpipe|lavapipe)\b/i;
const MESA_SINGLE_BUFFER_LIMIT_FALLBACK_PATTERN =
    /^(?:\[[^\]]+\]\s+)?GPU LOD unavailable \(Largest LOD GPU buffer [^\r\n;]+ exceeds single storage buffer limit [^\r\n;]+\); falling back to CPU\.$/;

export function isExpectedMissingVulkanError(output) {
    return typeof output === 'string' && MISSING_VULKAN_ERROR.test(output);
}

export function resolveE2eBackends({ rawBackends, hasGpuDevice, requireGpu = false, updateBaselines = false } = {}) {
    if (typeof hasGpuDevice !== 'boolean') {
        throw new Error('resolveE2eBackends requires boolean hasGpuDevice.');
    }
    if (requireGpu && !hasGpuDevice) {
        throw new Error('GPU device is required when --require-gpu is enabled.');
    }

    if (rawBackends === undefined) {
        if (updateBaselines) {
            return [hasGpuDevice ? 'gpu' : 'cpu'];
        }
        return hasGpuDevice ? ['gpu', 'cpu'] : ['cpu'];
    }

    if (typeof rawBackends !== 'string') {
        throw new Error('--backends must be a comma-separated string of "gpu" and/or "cpu".');
    }

    const backends = [];
    for (const rawToken of rawBackends.split(',')) {
        const token = rawToken.trim();
        if (token.length === 0) {
            throw new Error(`Invalid --backends value "${rawBackends}": empty backend token.`);
        }
        if (token !== 'gpu' && token !== 'cpu') {
            throw new Error(`Invalid --backends token "${token}" in "${rawBackends}". Expected "gpu" or "cpu".`);
        }
        if (!backends.includes(token)) {
            backends.push(token);
        }
    }

    if (backends.length === 0) {
        throw new Error('At least one backend ("gpu" or "cpu") must be selected.');
    }
    if (backends.includes('gpu') && !hasGpuDevice) {
        throw new Error('Cannot select "gpu" backend when no compatible GPU device is available.');
    }

    return backends;
}

function collectFallbackWarningLines(stdout, stderr) {
    const lines = [...normalizeLineEndings(stdout).split('\n'), ...normalizeLineEndings(stderr).split('\n')];
    return lines.map(line => line.trim()).filter(line => line.length > 0 && GPU_FALLBACK_WARNING_PATTERN.test(line));
}

export function assertNoGpuDeviceInitialized({ label, stdout = '', stderr = '' }) {
    if (typeof stdout !== 'string' || typeof stderr !== 'string') {
        throw new Error(`${label} requires string stdout and stderr.`);
    }

    if (
        GPU_DEVICE_BANNER_PATTERN.test(stdout) ||
        GPU_DEVICE_BANNER_PATTERN.test(stderr) ||
        GPU_TASK_BANNER_PATTERN.test(stdout) ||
        GPU_TASK_BANNER_PATTERN.test(stderr)
    ) {
        throw new Error(`${label} unexpectedly initialized a GPU device while running with backend="cpu".`);
    }

    const fallbackLines = collectFallbackWarningLines(stdout, stderr);
    if (fallbackLines.length > 0) {
        throw new Error(
            `${label} unexpectedly emitted a GPU fallback warning while running with backend="cpu": ${fallbackLines[0]}`,
        );
    }
}

export function assertNoUnexpectedGpuFallback({
    label,
    backend = 'gpu',
    taskKind,
    stdout = '',
    stderr = '',
    devices = [],
}) {
    if (taskKind !== 'auto' && taskKind !== 'auto-chunk') {
        throw new Error(`Unknown LOD task kind for ${label}: ${taskKind}`);
    }
    if (backend === 'cpu') {
        assertNoGpuDeviceInitialized({ label, stdout, stderr });
        return;
    }
    if (backend !== 'gpu') {
        throw new Error(`Unknown LOD backend for ${label}: ${backend}`);
    }
    if (typeof stdout !== 'string' || typeof stderr !== 'string') {
        throw new Error(`${label} requires string stdout and stderr.`);
    }

    const primaryDeviceName = Array.isArray(devices) && typeof devices[0]?.name === 'string' ? devices[0].name : '';
    const allowMesaSingleBufferFallback = taskKind === 'auto' && MESA_SOFTWARE_DEVICE_PATTERN.test(primaryDeviceName);

    for (const line of collectFallbackWarningLines(stdout, stderr)) {
        if (allowMesaSingleBufferFallback && MESA_SINGLE_BUFFER_LIMIT_FALLBACK_PATTERN.test(line)) {
            continue;
        }
        throw new Error(`${label} unexpectedly fell back from GPU to CPU: ${line}`);
    }

    if (!GPU_DEVICE_BANNER_PATTERN.test(stdout)) {
        throw new Error(
            `${label} did not log a GPU device initialization banner ("D3D12 device:" or "Vulkan device:") in stdout.`,
        );
    }
}

export function validateGpuListOutput(stdout, { requireDevice = false } = {}) {
    let devices;
    try {
        devices = JSON.parse(stdout);
    } catch (cause) {
        throw new Error(`--list-gpu did not return valid JSON: ${stdout}`, { cause });
    }

    if (!Array.isArray(devices)) {
        throw new Error('--list-gpu output must be a JSON array.');
    }
    if (requireDevice && devices.length === 0) {
        throw new Error('--list-gpu returned no GPU devices while --require-gpu is enabled.');
    }

    for (const [position, device] of devices.entries()) {
        if (!device || typeof device !== 'object' || Array.isArray(device)) {
            throw new Error(`--list-gpu[${position}] must be an object.`);
        }
        assertEqual(`--list-gpu[${position}].index`, device.index, position);
        if (typeof device.name !== 'string' || device.name.length === 0) {
            throw new Error(`--list-gpu[${position}].name must be a non-empty string.`);
        }
        for (const field of ['api', 'apiVersion', 'vendorId', 'deviceId']) {
            if (!Number.isInteger(device[field]) || device[field] < 0) {
                throw new Error(`--list-gpu[${position}].${field} must be a non-negative integer.`);
            }
        }
        if (typeof device.uuid !== 'string' || device.uuid.length === 0) {
            throw new Error(`--list-gpu[${position}].uuid must be a non-empty string.`);
        }
    }

    return devices;
}

export function buildSceneBaseline({ scene, outDir, lodOutDir = outDir, autoLog, autoChunkLog, splitLog }) {
    const autoTarget = path.join(lodOutDir, `${scene}.spz`);
    assertExpectedKind(`${scene} lod:auto`, autoTarget, 'file');
    const autoFiles = listFiles(autoTarget);
    assertNonEmptyFiles(`${scene} lod:auto`, autoFiles);
    assertEqual(`${scene} lod:auto output file count`, autoFiles.length, 1);

    const normalizedAuto = normalizeAutoLog(autoLog);
    assertNormalizedLogConsistency(`${scene} lod:auto`, normalizedAuto);

    const chunkTarget = path.join(lodOutDir, scene);
    assertExpectedKind(`${scene} lod:auto-chunk`, chunkTarget, 'directory');
    const chunkFiles = listFiles(chunkTarget);
    assertNonEmptyFiles(`${scene} lod:auto-chunk`, chunkFiles);

    const lodMeta = readJson(path.join(chunkTarget, 'lod-meta.json'));
    validateLodMeta(`${scene} lod:auto-chunk`, chunkTarget, lodMeta);
    assertEqual(`${scene} lod:auto-chunk output file count`, chunkFiles.length, lodMeta.files.length + 1);

    const normalizedAutoChunk = normalizeAutoChunkLog(autoChunkLog);
    assertNormalizedLogConsistency(`${scene} lod:auto-chunk`, normalizedAutoChunk);
    assertAutoChunkLogMatchesMeta(`${scene} lod:auto-chunk log/lod-meta`, normalizedAutoChunk, lodMeta);

    const splitTarget = path.join(outDir, `${scene}-split`);
    assertExpectedKind(`${scene} split`, splitTarget, 'directory');
    const splitFiles = listFiles(splitTarget);
    assertNonEmptyFiles(`${scene} split`, splitFiles);

    const normalizedSplit = normalizeSplitLog(splitLog);
    assertNormalizedLogConsistency(`${scene} split`, normalizedSplit);
    assertSplitLogMatchesMeta(`${scene} split/lod-meta`, normalizedSplit, lodMeta);
    assertEqual(`${scene} split output file count`, splitFiles.length, normalizedSplit.bundle.files);
    for (const entry of normalizedSplit.writes) {
        const expectedFile = path.join(splitTarget, entry.file);
        if (!fs.existsSync(expectedFile)) {
            throw new Error(`${scene} split is missing expected block file: ${entry.file}`);
        }
    }

    return {
        auto: normalizedAuto,
        autoChunk: normalizedAutoChunk,
        split: normalizedSplit,
        lodMeta,
    };
}

export function verifySceneOutput({ scene, outDir, lodOutDir = outDir, autoLog, autoChunkLog, splitLog, baseline }) {
    const current = buildSceneBaseline({ scene, outDir, lodOutDir, autoLog, autoChunkLog, splitLog });

    assertNormalizedLogMatchesBaseline(`${scene} lod:auto normalized log`, current.auto, baseline.auto);
    assertLodMetaMatchesBaseline(`${scene} lod:auto-chunk lod-meta.json`, current.lodMeta, baseline.lodMeta);
    assertNormalizedLogMatchesBaseline(`${scene} lod:auto-chunk normalized log`, current.autoChunk, baseline.autoChunk);
    assertNormalizedLogMatchesBaseline(`${scene} split normalized log`, current.split, baseline.split);

    const expectedChunkFiles = baseline.lodMeta.files.length + 1;
    const actualChunkFiles = listFiles(path.join(lodOutDir, scene)).length;
    assertEqual(`${scene} lod:auto-chunk baseline output file count`, actualChunkFiles, expectedChunkFiles);

    const actualSplitFiles = listFiles(path.join(outDir, `${scene}-split`)).length;
    assertEqual(`${scene} split baseline output file count`, actualSplitFiles, baseline.split.bundle.files);

    return current;
}

export function verifyPlyRoundtrip({ plyPath, readLog, expectedCount, expectedSh }) {
    if (!fs.existsSync(plyPath)) {
        throw new Error(`Missing PLY roundtrip file: ${plyPath}`);
    }
    const size = fs.statSync(plyPath).size;
    if (size <= PLY_STREAMING_MIN_BYTES) {
        throw new Error(
            `PLY roundtrip file is too small to exercise multi-batch streaming: ${size} bytes (expected > ${PLY_STREAMING_MIN_BYTES})`,
        );
    }

    const parsed = parseReadLog(readLog);
    assertEqual('PLY roundtrip read count', parsed.count, expectedCount);
    assertEqual('PLY roundtrip read SH', parsed.sh, expectedSh);
    return { size, ...parsed };
}
