import { rm } from 'node:fs/promises';
import { relative, resolve } from 'node:path';
import { runCli } from './lib/process.mjs';
import { isInsideDir, readPackageJson, resolvePackageRoot, toPosixPath } from './lib/workspace.mjs';

const args = process.argv.slice(2);

await runCli(() => cleanPackage({ targets: args.length > 0 ? args : ['dist'] }));

async function cleanPackage({ packageRoot = '.', targets = ['dist'] } = {}) {
    const resolvedRoot = resolvePackageRoot(packageRoot);
    const packageName = readPackageJson(resolvedRoot).name ?? resolvedRoot;
    const uniqueTargets = [...new Set(targets.map(target => resolve(resolvedRoot, target)))];

    for (const targetDir of uniqueTargets) {
        if (!isInsideDir(resolvedRoot, targetDir) || targetDir === resolvedRoot) {
            throw new Error(`Refusing to clean path outside package subdirectories: ${targetDir}`);
        }

        await rm(targetDir, { recursive: true, force: true });
        console.log(`[package-clean] Removed ${toPosixPath(relative(resolvedRoot, targetDir))} for ${packageName}.`);
    }
}
