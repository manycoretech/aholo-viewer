import { spawn } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { Readable } from 'node:stream';
import { pipeline } from 'node:stream/promises';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { parseArgs } from 'node:util';
import {
    assertNoUnexpectedGpuFallback,
    buildSceneBaseline,
    isExpectedMissingVulkanError,
    resolveE2eBackends,
    validateGpuListOutput,
    verifyPlyRoundtrip,
    verifySceneOutput,
} from './verify.mjs';

const E2E_DIR = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(E2E_DIR, '../../../../..');
const DATASETS_FILE = path.join(E2E_DIR, 'datasets.json');
const BASELINES_DIR = path.join(E2E_DIR, 'baselines');
const DOWNLOAD_RETRIES = 3;

function defaultBinaryPath() {
    if (process.env.SPLAT_TRANSFORM_EXECUTABLE) {
        return path.resolve(process.env.SPLAT_TRANSFORM_EXECUTABLE);
    }
    const suffix = process.platform === 'win32' ? '-msvc' : process.platform === 'linux' ? '-gnu' : '';
    const executable = process.platform === 'win32' ? 'splat-transform.exe' : 'splat-transform';
    return path.join(
        REPO_ROOT,
        'packages',
        'splat-transform-native',
        `splat-transform-${process.platform}-${process.arch}${suffix}`,
        executable,
    );
}

function readJson(file) {
    return JSON.parse(fs.readFileSync(file, 'utf8'));
}

function loadDatasets() {
    const config = readJson(DATASETS_FILE);
    if (!config?.scenes || typeof config.scenes !== 'object') {
        throw new Error(`Invalid dataset configuration: ${DATASETS_FILE}`);
    }
    return config.scenes;
}

function resolveSelectedScenes(allScenes, requested) {
    const names = requested && requested.length > 0 ? requested : Object.keys(allScenes);
    for (const name of names) {
        if (!Object.hasOwn(allScenes, name)) {
            throw new Error(`Unknown scene "${name}". Available scenes: ${Object.keys(allScenes).join(', ')}`);
        }
    }
    return names;
}

async function downloadFile(url, destination) {
    const tempFile = `${destination}.part`;
    fs.mkdirSync(path.dirname(destination), { recursive: true });

    let lastError;
    for (let attempt = 1; attempt <= DOWNLOAD_RETRIES; attempt += 1) {
        try {
            const response = await fetch(url, { redirect: 'follow' });
            if (!response.ok || !response.body) {
                throw new Error(`HTTP ${response.status} ${response.statusText}`);
            }

            await pipeline(Readable.fromWeb(response.body), fs.createWriteStream(tempFile));

            const size = fs.statSync(tempFile).size;
            if (size <= 0) {
                throw new Error('Downloaded file is empty.');
            }
            fs.renameSync(tempFile, destination);
            return size;
        } catch (error) {
            lastError = error;
            fs.rmSync(tempFile, { force: true });
            if (attempt < DOWNLOAD_RETRIES) {
                const delayMs = attempt * 2000;
                console.warn(
                    `[e2e] download attempt ${attempt}/${DOWNLOAD_RETRIES} failed for ${url}: ${error.message}; retrying in ${delayMs}ms`,
                );
                await new Promise(resolve => {
                    setTimeout(resolve, delayMs);
                });
            }
        }
    }

    throw new Error(`Failed to download ${url} after ${DOWNLOAD_RETRIES} attempts: ${lastError?.message}`, {
        cause: lastError,
    });
}

async function ensureDataset(scene, config, dataDir, { allowDownload }) {
    const destination = path.join(dataDir, config.file);
    if (fs.existsSync(destination) && fs.statSync(destination).size > 0) {
        const sizeMb = (fs.statSync(destination).size / (1024 * 1024)).toFixed(2);
        console.log(`[e2e] dataset ${scene}: cached ${destination} (${sizeMb} MiB)`);
        return destination;
    }

    if (!allowDownload) {
        throw new Error(`Missing cached dataset for "${scene}": ${destination}`);
    }
    if (!config.url || !/^https?:\/\//.test(config.url)) {
        throw new Error(
            `Dataset "${scene}" is missing locally (${destination}) and has no public URL configured in ${DATASETS_FILE}.`,
        );
    }

    console.log(`[e2e] dataset ${scene}: downloading ${config.url}`);
    const size = await downloadFile(config.url, destination);
    const sizeMb = (size / (1024 * 1024)).toFixed(2);
    console.log(`[e2e] dataset ${scene}: downloaded ${destination} (${sizeMb} MiB)`);
    return destination;
}

function runBinary(binary, args, { input, streamOutput = true, cwd = REPO_ROOT, allowNonZeroExit = false } = {}) {
    return new Promise((resolve, reject) => {
        const child = spawn(binary, args, {
            cwd,
            stdio: [input === undefined ? 'ignore' : 'pipe', 'pipe', 'pipe'],
            windowsHide: true,
        });

        let stdout = '';
        let stderr = '';

        child.stdout.setEncoding('utf8');
        child.stdout.on('data', chunk => {
            stdout += chunk;
            if (streamOutput) {
                process.stdout.write(chunk);
            }
        });

        child.stderr.setEncoding('utf8');
        child.stderr.on('data', chunk => {
            stderr += chunk;
            if (streamOutput) {
                process.stderr.write(chunk);
            }
        });

        child.once('error', reject);
        child.once('close', (code, signal) => {
            if (code === 0 || (allowNonZeroExit && signal === null)) {
                resolve({ code: code ?? 0, signal, stdout, stderr });
            } else {
                const detail = stderr.trim() || stdout.trim();
                reject(
                    new Error(
                        `${path.basename(binary)} ${args.join(' ')} exited with ${signal ?? code}${detail ? `\n${detail}` : ''}`,
                    ),
                );
            }
        });

        if (input !== undefined) {
            child.stdin.on('error', error => {
                if (error.code !== 'EPIPE') {
                    child.kill();
                    reject(error);
                }
            });
            child.stdin.end(input);
        }
    });
}

async function runPipeline(binary, pipelineConfig, { logFile } = {}) {
    const result = await runBinary(binary, ['-'], {
        input: JSON.stringify(pipelineConfig),
        streamOutput: true,
    });

    if (logFile) {
        fs.mkdirSync(path.dirname(logFile), { recursive: true });
        fs.writeFileSync(logFile, result.stdout, 'utf8');
        const stderrLogFile = logFile.endsWith('.log') ? `${logFile.slice(0, -4)}.stderr.log` : `${logFile}.stderr.log`;
        if (result.stderr.length > 0) {
            fs.writeFileSync(stderrLogFile, result.stderr, 'utf8');
        } else {
            fs.rmSync(stderrLogFile, { force: true });
        }
    }

    return { stdout: result.stdout, stderr: result.stderr };
}

function createAutoLodPipeline(inputPath, outputPath, { backend } = {}) {
    return {
        version: 2,
        base: 'workDir',
        ...(backend !== undefined ? { backend } : {}),
        tasks: [
            { id: '0', type: 'Read', config: { inputs: [inputPath], output: 'cache0' } },
            { id: '1', type: 'AutoLod', config: { input: 'cache0', output: 'cache0', ratio: 0.3 } },
            { id: '2', type: 'Write', config: { input: 'cache0', output: outputPath } },
        ],
    };
}

function createAutoChunkLodPipeline(inputPath, outputDir, { splitNormal, backend } = {}) {
    const config = { input: 'cache0', output: 'cache0', type: 'spz' };
    if (splitNormal !== undefined) {
        config.splitNormal = splitNormal;
    }
    return {
        version: 2,
        base: 'workDir',
        ...(backend !== undefined ? { backend } : {}),
        tasks: [
            { id: '0', type: 'Read', config: { inputs: [inputPath], output: 'cache0' } },
            { id: '1', type: 'AutoChunkLod', config },
            { id: '2', type: 'Write', config: { input: 'cache0', output: outputDir } },
        ],
    };
}

function createSplitPipeline(inputPath, outputDir, { splitNormal } = {}) {
    const config = { input: 'cache0', output: 'cache0', type: 'spz' };
    if (splitNormal !== undefined) {
        config.splitNormal = splitNormal;
    }
    return {
        version: 2,
        base: 'workDir',
        tasks: [
            { id: '0', type: 'Read', config: { inputs: [inputPath], output: 'cache0' } },
            { id: '1', type: 'Split', config },
            { id: '2', type: 'Write', config: { input: 'cache0', output: outputDir } },
        ],
    };
}

function createConvertPipeline(inputPath, outputPath) {
    return {
        version: 2,
        base: 'workDir',
        tasks: [
            { id: '0', type: 'Read', config: { inputs: [inputPath], output: 'cache0' } },
            { id: '1', type: 'Write', config: { input: 'cache0', output: outputPath } },
        ],
    };
}

function createReadOnlyPipeline(inputPath) {
    return {
        version: 2,
        base: 'workDir',
        tasks: [{ id: '0', type: 'Read', config: { inputs: [inputPath], output: 'cache0' } }],
    };
}

async function runPlyRoundtrip(binary, inputPath, outDir, expectedCount, expectedSh) {
    const plyPath = path.join(outDir, 'bear-roundtrip.ply');
    console.log('[e2e] running bear PLY streaming roundtrip');
    try {
        await runPipeline(binary, createConvertPipeline(inputPath, plyPath));
        const { stdout: readLog } = await runPipeline(binary, createReadOnlyPipeline(plyPath));
        const info = verifyPlyRoundtrip({ plyPath, readLog, expectedCount, expectedSh });
        const sizeMb = (info.size / (1024 * 1024)).toFixed(2);
        console.log(`[e2e] pass bear PLY roundtrip: ${sizeMb} MiB, counts=${info.count}, SH=${info.sh}`);
    } finally {
        fs.rmSync(plyPath, { force: true });
    }
}

async function main() {
    const { values } = parseArgs({
        options: {
            binary: { type: 'string' },
            backends: { type: 'string' },
            'data-dir': { type: 'string' },
            'out-dir': { type: 'string' },
            scene: { type: 'string', multiple: true },
            'download-only': { type: 'boolean', default: false },
            'no-download': { type: 'boolean', default: false },
            'require-gpu': { type: 'boolean', default: false },
            'skip-ply-roundtrip': { type: 'boolean', default: false },
            'update-baselines': { type: 'boolean', default: false },
        },
        strict: true,
    });

    if (values.backends !== undefined) {
        // Validate CLI syntax before potentially downloading large datasets.
        resolveE2eBackends({ rawBackends: values.backends, hasGpuDevice: true });
    }

    const allScenes = loadDatasets();
    const selectedScenes = resolveSelectedScenes(allScenes, values.scene);
    const defaultRoot = path.join(os.tmpdir(), 'aholo-splat-transform-e2e');
    const dataDir = path.resolve(
        values['data-dir'] || process.env.SPLAT_E2E_DATA_DIR || path.join(defaultRoot, 'data'),
    );
    const outDir = path.resolve(values['out-dir'] || process.env.SPLAT_E2E_OUT_DIR || path.join(defaultRoot, 'out'));

    const datasetPaths = new Map();
    for (const scene of selectedScenes) {
        const datasetPath = await ensureDataset(scene, allScenes[scene], dataDir, {
            allowDownload: !values['no-download'],
        });
        datasetPaths.set(scene, datasetPath);
    }

    if (values['download-only']) {
        console.log(`[e2e] datasets ready in ${dataDir}`);
        return;
    }

    const binary = path.resolve(values.binary || defaultBinaryPath());
    if (!fs.existsSync(binary)) {
        throw new Error(`Native binary not found: ${binary}`);
    }

    const version = await runBinary(binary, ['--version'], { streamOutput: false });
    console.log(`[e2e] binary: ${binary} (version ${version.stdout.trim()})`);

    let devices = [];
    const gpuList = await runBinary(binary, ['--list-gpu'], {
        streamOutput: false,
        allowNonZeroExit: !values['require-gpu'],
    });
    if (gpuList.code === 0) {
        devices = validateGpuListOutput(gpuList.stdout, { requireDevice: values['require-gpu'] });
        console.log(`[e2e] --list-gpu: ${devices.length} device(s)${devices.length ? ` (${devices[0].name})` : ''}`);
    } else {
        const detail = gpuList.stderr.trim() || gpuList.stdout.trim();
        if (gpuList.code !== 1 || !isExpectedMissingVulkanError(detail)) {
            throw new Error(
                `--list-gpu failed unexpectedly with exit code ${gpuList.code}${detail ? `\n${detail}` : ''}`,
            );
        }
        console.log(`[e2e] --list-gpu: no compatible Vulkan driver (${detail})`);
    }

    const selectedBackends = resolveE2eBackends({
        rawBackends: values.backends,
        hasGpuDevice: devices.length > 0,
        requireGpu: values['require-gpu'],
        updateBaselines: values['update-baselines'],
    });
    console.log(`[e2e] backends: ${selectedBackends.join(', ')}`);

    fs.mkdirSync(path.join(outDir, 'logs'), { recursive: true });

    for (const scene of selectedScenes) {
        const sceneConfig = allScenes[scene];
        const inputPath = datasetPaths.get(scene);
        const splitOut = path.join(outDir, `${scene}-split`);
        const splitLogFile = path.join(outDir, 'logs', `${scene}-split.log`);
        const splitOptions = sceneConfig.splitNormal ? { splitNormal: sceneConfig.splitNormal } : {};
        const splitLabel = sceneConfig.splitNormal ? ` (splitNormal=${sceneConfig.splitNormal})` : '';
        const baselineFile = path.join(BASELINES_DIR, `${scene}.json`);

        console.log(`[e2e] running ${scene} split${splitLabel}`);
        const { stdout: splitLog } = await runPipeline(binary, createSplitPipeline(inputPath, splitOut, splitOptions), {
            logFile: splitLogFile,
        });

        for (const [backendIndex, backend] of selectedBackends.entries()) {
            const lodOutDir = path.join(outDir, backend);
            fs.mkdirSync(lodOutDir, { recursive: true });
            const autoOut = path.join(lodOutDir, `${scene}.spz`);
            const chunkOut = path.join(lodOutDir, scene);
            const autoLogFile = path.join(outDir, 'logs', `${scene}-${backend}-auto.log`);
            const chunkLogFile = path.join(outDir, 'logs', `${scene}-${backend}-auto-chunk.log`);

            console.log(`[e2e] running ${scene} lod:auto (${backend})`);
            const autoRun = await runPipeline(binary, createAutoLodPipeline(inputPath, autoOut, { backend }), {
                logFile: autoLogFile,
            });
            assertNoUnexpectedGpuFallback({
                label: `${scene} lod:auto (${backend})`,
                backend,
                taskKind: 'auto',
                stdout: autoRun.stdout,
                stderr: autoRun.stderr,
                devices,
            });

            console.log(`[e2e] running ${scene} lod:auto-chunk (${backend})${splitLabel}`);
            const autoChunkRun = await runPipeline(
                binary,
                createAutoChunkLodPipeline(inputPath, chunkOut, { ...splitOptions, backend }),
                { logFile: chunkLogFile },
            );
            assertNoUnexpectedGpuFallback({
                label: `${scene} lod:auto-chunk (${backend})`,
                backend,
                taskKind: 'auto-chunk',
                stdout: autoChunkRun.stdout,
                stderr: autoChunkRun.stderr,
                devices,
            });

            if (values['update-baselines'] && backendIndex === 0) {
                const baseline = buildSceneBaseline({
                    scene,
                    outDir,
                    lodOutDir,
                    autoLog: autoRun.stdout,
                    autoChunkLog: autoChunkRun.stdout,
                    splitLog,
                });
                fs.mkdirSync(BASELINES_DIR, { recursive: true });
                fs.writeFileSync(baselineFile, `${JSON.stringify(baseline, null, 2)}\n`, 'utf8');
                console.log(`[e2e] updated baseline (${backend}): ${baselineFile}`);
                verifySceneOutput({
                    scene,
                    outDir,
                    lodOutDir,
                    autoLog: autoRun.stdout,
                    autoChunkLog: autoChunkRun.stdout,
                    splitLog,
                    baseline,
                });
            } else {
                const baseline = readJson(baselineFile);
                const verified = verifySceneOutput({
                    scene,
                    outDir,
                    lodOutDir,
                    autoLog: autoRun.stdout,
                    autoChunkLog: autoChunkRun.stdout,
                    splitLog,
                    baseline,
                });
                console.log(
                    `[e2e] pass ${scene} (${backend}): auto=${verified.auto.result.count} pts, chunk=${verified.lodMeta.tree.length} blocks / ${verified.lodMeta.files.length} files, split=${verified.split.bundle.files} blocks`,
                );
            }
        }

        if (scene === 'bear' && !values['skip-ply-roundtrip']) {
            const expected = readJson(baselineFile).auto.read;
            await runPlyRoundtrip(binary, inputPath, outDir, expected.count, expected.sh);
        }
    }
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
    await main();
}
