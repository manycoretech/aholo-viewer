import { join } from 'node:path';
import { isMainModule, readPackageJson, runCommandOrExit, runPnpmOrExit, workspaceRoot } from './package-utils.mjs';
import {
    collectConsumedEgsPackages,
    computeEgsInputFingerprint,
    getEgsDependencyNames,
    isEgsTypesUpToDate,
    writeEgsTypesStamp,
} from './bundler/egs-workspace.mjs';

const egsRoot = join(workspaceRoot, 'external/egs-core');
const rendererRoot = join(workspaceRoot, 'packages/renderer');
const stampFilePath = join(workspaceRoot, 'node_modules/.cache/aholo-egs-types-stamp.json');

export function prepareEgsTypes({
    skip = process.env.AHOLO_SKIP_EGS_TYPES === '1',
    force = process.env.AHOLO_FORCE_EGS_TYPES === '1',
} = {}) {
    if (skip) {
        console.log('[egs-types] Skipping EGS type preparation because AHOLO_SKIP_EGS_TYPES=1.');
        return;
    }

    runCommandOrExit(process.execPath, [join(workspaceRoot, 'scripts/ensure-submodules.mjs')], {
        cwd: workspaceRoot,
        label: 'node scripts/ensure-submodules.mjs',
    });

    const directPackages = getEgsDependencyNames(readPackageJson(rendererRoot));

    if (directPackages.length === 0) {
        throw new Error('Unable to discover @qunhe/* dependencies from packages/renderer/package.json.');
    }

    const consumedPackages = collectConsumedEgsPackages(egsRoot, directPackages);
    const fingerprint = computeEgsInputFingerprint(workspaceRoot, egsRoot, consumedPackages);

    if (!force && isEgsTypesUpToDate(stampFilePath, consumedPackages, fingerprint)) {
        console.log('[egs-types] Up to date (skipped).');
        return;
    }

    const filterArgs = [...directPackages.map(name => `--filter=${name}...`), '--filter=!@internal/*'];

    runPnpmOrExit(['run', ...filterArgs, '-r', '--if-present', 'build:types:release'], {
        cwd: workspaceRoot,
        label: `pnpm run ${filterArgs.join(' ')} -r --if-present build:types:release`,
    });

    writeEgsTypesStamp(stampFilePath, consumedPackages, fingerprint);
    console.log('[egs-types] Ready.');
}

if (isMainModule(import.meta.url)) {
    prepareEgsTypes();
}
