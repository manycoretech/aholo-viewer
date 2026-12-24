import { cp, mkdir, rm } from 'node:fs/promises';
import { dirname, resolve } from 'node:path';
import { rollup } from '@internal/utils/dts-rollup.js';
import { execCommand } from '../lib/process.mjs';
import { toPosixPath } from '../lib/workspace.mjs';
import { getEgsDependencyNames } from './egs-workspace.mjs';

export async function buildPackageDeclarations({
    packageRoot,
    packageName,
    packageJson,
    packageRequire,
    declarationOutput,
}) {
    const tempTypesDir = resolve(packageRoot, 'build');
    const bundledPackages = getEgsDependencyNames(packageJson);

    if (bundledPackages.length === 0) {
        throw new Error(`Unable to discover @qunhe/* dependencies in ${packageName}.`);
    }

    await mkdir(dirname(declarationOutput), { recursive: true });
    await rm(tempTypesDir, { recursive: true, force: true });
    await mkdir(tempTypesDir, { recursive: true });

    try {
        execCommand(
            process.execPath,
            [
                resolveTscEntryPath(packageRequire),
                '--emitDeclarationOnly',
                '--declarationMap',
                'false',
                '--outDir',
                toPosixPath(tempTypesDir),
            ],
            {
                cwd: packageRoot,
                label: 'tsc --emitDeclarationOnly',
            },
        );

        rollup(packageRoot, {
            extractorConfig: {
                bundledPackages,
            },
        });

        await cp(resolve(tempTypesDir, 'index.d.ts'), declarationOutput, { force: true });
    } finally {
        await rm(tempTypesDir, { recursive: true, force: true });
    }
}

function resolveTscEntryPath(packageRequire) {
    const tsPackageJsonPath = packageRequire.resolve('typescript/package.json');
    const tsPackageJson = packageRequire(tsPackageJsonPath);
    const tscBin = typeof tsPackageJson.bin === 'string' ? tsPackageJson.bin : tsPackageJson.bin?.tsc;

    return resolve(dirname(tsPackageJsonPath), tscBin ?? 'bin/tsc');
}
