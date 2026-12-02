import { existsSync } from 'node:fs';
import { cp, mkdir, readdir, readFile, rm } from 'node:fs/promises';
import { createRequire } from 'node:module';
import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { isMainModule, readPackageJson, resolvePackagePath, resolvePackageRoot } from './package-utils.mjs';
import { RENDERER_COPIED_FILES, RENDERER_INLINE_ASSETS, RENDERER_WORKERS } from './bundler/config.mjs';
import { buildPackageDeclarations } from './bundler/declarations.mjs';
import { createInlineAssetsPlugin, createNodeBuiltinsShimPlugin } from './bundler/inline-assets-plugin.mjs';

export async function buildPackage({ packageRoot, runtimeOnly = false } = {}) {
    const resolvedRoot = resolvePackageRoot(packageRoot ?? '.');
    const packageJson = readPackageJson(resolvedRoot);
    const packageName = packageJson.name ?? resolvedRoot;
    const packageRequire = createRequire(resolve(resolvedRoot, 'package.json'));
    const [{ build }, { default: ts }] = await Promise.all([
        importPackageDependency(packageRequire, packageName, 'esbuild'),
        importPackageDependency(packageRequire, packageName, 'typescript'),
    ]);

    const srcEntry = resolvePackagePath(resolvedRoot, 'src/index.ts', 'source entry');
    const runtimeDir = resolvePackagePath(resolvedRoot, 'dist', 'runtime output');
    const declarationOutput = resolvePackagePath(resolvedRoot, 'dist/index.d.ts', 'declaration output');
    const skipDeclarations = runtimeOnly && existsSync(declarationOutput);

    if (runtimeOnly && !skipDeclarations) {
        console.log(`[package-build] ${packageName} is missing dist/index.d.ts; running full build.`);
    }

    await cleanOutputDirectory(runtimeDir, declarationOutput, skipDeclarations);
    await mkdir(runtimeDir, { recursive: true });

    await bundleRuntime({
        build,
        ts,
        packageRoot: resolvedRoot,
        srcEntry,
        runtimeDir,
    });

    if (!skipDeclarations) {
        await buildPackageDeclarations({
            packageRoot: resolvedRoot,
            packageName,
            packageJson,
            packageRequire,
            declarationOutput,
        });
    }

    console.log(`[package-build] Built ${packageName}${skipDeclarations ? ' (runtime only)' : ''}.`);
}

async function bundleRuntime({ build, ts, packageRoot, srcEntry, runtimeDir }) {
    const sharedOptions = {
        absWorkingDir: packageRoot,
        bundle: true,
        charset: 'utf8',
        define: {
            'process.env.NODE_ENV': '"production"',
        },
        format: 'esm',
        logLevel: 'info',
        platform: 'browser',
        target: 'es2020',
        treeShaking: true,
        loader: {
            '.jpg': 'dataurl',
            '.png': 'dataurl',
        },
    };

    const inlineTexts = await prepareInlineTexts(build, sharedOptions);

    await build({
        ...sharedOptions,
        chunkNames: 'chunks/[name]-[hash]',
        entryPoints: [srcEntry],
        minify: false,
        outdir: runtimeDir,
        sourcemap: true,
        splitting: true,
        plugins: [
            createInlineAssetsPlugin({ ts, workers: RENDERER_WORKERS, inlineTexts }),
            createNodeBuiltinsShimPlugin(),
        ],
    });

    await Promise.all(RENDERER_COPIED_FILES.map(file => cp(file.from, resolve(runtimeDir, file.to))));
}

async function prepareInlineTexts(build, sharedOptions) {
    const workerEntries = RENDERER_WORKERS.map(async worker => {
        const result = await build({
            ...sharedOptions,
            entryPoints: [worker.entry],
            minify: true,
            sourcemap: false,
            write: false,
            plugins: [createNodeBuiltinsShimPlugin()],
        });

        if (result.outputFiles.length !== 1) {
            throw new Error(`Expected single bundled output for ${worker.entryLabel}.`);
        }

        return [worker.id, result.outputFiles[0].text];
    });

    const assetEntries = RENDERER_INLINE_ASSETS.map(async asset => [asset.id, await readFile(asset.path, 'utf8')]);

    return new Map(await Promise.all([...workerEntries, ...assetEntries]));
}

async function cleanOutputDirectory(runtimeDir, declarationOutput, preserveDeclaration) {
    if (!preserveDeclaration) {
        await rm(runtimeDir, { recursive: true, force: true });
        return;
    }

    if (!existsSync(runtimeDir)) {
        return;
    }

    const preservedPath = resolve(declarationOutput);

    await Promise.all(
        (await readdir(runtimeDir))
            .map(entry => resolve(runtimeDir, entry))
            .filter(entryPath => entryPath !== preservedPath)
            .map(entryPath => rm(entryPath, { recursive: true, force: true })),
    );
}

async function importPackageDependency(packageRequire, packageName, dependencyName) {
    try {
        return await import(pathToFileURL(packageRequire.resolve(dependencyName)).href);
    } catch (error) {
        throw new Error(
            `Unable to load ${dependencyName} from ${packageName}. Is it listed in that package's dependencies?`,
            { cause: error },
        );
    }
}

function parseCliArgs(argv) {
    return {
        packageRoot: argv.find(arg => !arg.startsWith('-')),
        runtimeOnly: argv.includes('--runtime-only') || process.env.AHOLO_SKIP_DECLARATIONS === '1',
    };
}

if (isMainModule(import.meta.url)) {
    await buildPackage(parseCliArgs(process.argv.slice(2)));
}
