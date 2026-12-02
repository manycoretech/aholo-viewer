import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, readdirSync, readFileSync, statSync, writeFileSync } from 'node:fs';
import { dirname, join, relative, resolve } from 'node:path';
import { listFiles, readJsonFile, toPosixPath } from '../package-utils.mjs';
import { EGS_PACKAGE_SCOPE } from './config.mjs';

const SKIP_DIRS = ['build', 'dist', 'node_modules'];

export function getEgsDependencyNames(metadata) {
    const groups = [
        metadata.dependencies,
        metadata.devDependencies,
        metadata.peerDependencies,
        metadata.optionalDependencies,
    ];
    const names = new Set();

    for (const group of groups) {
        if (!group || typeof group !== 'object') {
            continue;
        }

        for (const name of Object.keys(group)) {
            if (name.startsWith(EGS_PACKAGE_SCOPE)) {
                names.add(name);
            }
        }
    }

    return [...names].sort();
}

export function collectConsumedEgsPackages(egsRoot, entryPackageNames) {
    const packagesByName = discoverEgsPackages(join(egsRoot, 'packages'));
    const visited = new Map();
    const queue = [...entryPackageNames];

    while (queue.length > 0) {
        const name = queue.shift();

        if (!name || visited.has(name)) {
            continue;
        }

        const pkg = packagesByName.get(name);

        if (!pkg) {
            continue;
        }

        visited.set(name, pkg);

        for (const dependencyName of getEgsDependencyNames(pkg.manifest)) {
            if (!visited.has(dependencyName)) {
                queue.push(dependencyName);
            }
        }
    }

    return [...visited.values()].sort((left, right) => left.name.localeCompare(right.name));
}

export function computeEgsInputFingerprint(workspaceRoot, egsRoot, packages) {
    const hash = createHash('sha256');
    const trackedFiles = new Set();

    for (const pkg of packages) {
        for (const filePath of listFiles(pkg.root, { skipDirectories: SKIP_DIRS })) {
            trackedFiles.add(filePath);
        }
    }

    for (const toolDir of ['tools/utils', 'tools/cli']) {
        for (const filePath of listFiles(join(egsRoot, toolDir), { skipDirectories: ['node_modules'] })) {
            trackedFiles.add(filePath);
        }
    }

    const lockfilePath = join(workspaceRoot, 'pnpm-lock.yaml');

    if (existsSync(lockfilePath)) {
        trackedFiles.add(lockfilePath);
    }

    for (const filePath of [...trackedFiles].sort()) {
        const stat = statSync(filePath);
        const relPath = toPosixPath(relative(workspaceRoot, filePath));
        hash.update(`${relPath}\0${stat.size}\0${Math.trunc(stat.mtimeMs)}\n`);
    }

    return hash.digest('hex');
}

export function isEgsTypesUpToDate(stampFilePath, packages, fingerprint) {
    if (!existsSync(stampFilePath)) {
        return false;
    }

    let stamp;

    try {
        stamp = JSON.parse(readFileSync(stampFilePath, 'utf8'));
    } catch {
        return false;
    }

    if (stamp?.fingerprint !== fingerprint) {
        return false;
    }

    const expectedOutputs = getExpectedDeclarationOutputs(packages);

    return expectedOutputs.length > 0 && expectedOutputs.every(outputPath => existsSync(outputPath));
}

export function writeEgsTypesStamp(stampFilePath, packages, fingerprint) {
    mkdirSync(dirname(stampFilePath), { recursive: true });
    writeFileSync(
        stampFilePath,
        `${JSON.stringify({ fingerprint, packages: packages.map(pkg => pkg.name) }, null, 2)}\n`,
        'utf8',
    );
}

function discoverEgsPackages(rootDir) {
    const byName = new Map();
    const skipDirSet = new Set(SKIP_DIRS);

    function walk(dir) {
        if (!existsSync(dir)) {
            return;
        }

        const manifestPath = join(dir, 'package.json');

        if (existsSync(manifestPath)) {
            const manifest = readJsonFile(manifestPath, 'EGS package manifest');

            if (typeof manifest.name === 'string' && manifest.name.startsWith(EGS_PACKAGE_SCOPE)) {
                byName.set(manifest.name, { name: manifest.name, root: dir, manifest });
            }

            return;
        }

        for (const entry of readdirSync(dir, { withFileTypes: true })) {
            if (entry.isDirectory() && !skipDirSet.has(entry.name)) {
                walk(join(dir, entry.name));
            }
        }
    }

    walk(rootDir);
    return byName;
}

function getExpectedDeclarationOutputs(packages) {
    const outputs = [];

    for (const pkg of packages) {
        if (!pkg.manifest.scripts?.['build:types:release']) {
            continue;
        }

        const declaration = pkg.manifest.types ?? pkg.manifest.typings;

        if (!declaration) {
            continue;
        }

        const publishRoot =
            typeof pkg.manifest.release?.publishRoot === 'string' ? pkg.manifest.release.publishRoot : '.';
        outputs.push(resolve(pkg.root, publishRoot, declaration));
    }

    return outputs;
}
