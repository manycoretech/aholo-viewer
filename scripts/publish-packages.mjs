import {
    appendFileSync,
    chmodSync,
    copyFileSync,
    existsSync,
    readFileSync,
    rmSync,
    statSync,
    writeFileSync,
} from 'node:fs';
import { join, resolve } from 'node:path';
import { applyCatalogs, resolveCatalogs } from '@internal/utils/catalogs.js';
import { execNpm, execPnpm, listWorkspacePackages, runCli, runNpm } from './lib/process.mjs';
import { workspaceRoot } from './lib/workspace.mjs';
import { getReleaseConfig } from './release-config.mjs';

const SPLAT_TRANSFORM_NAME = '@manycore/aholo-splat-transform';
const NPM_REGISTRY = 'https://registry.npmjs.org';
const ROOT_LICENSE_PATH = resolve(workspaceRoot, 'LICENSE');
const THIRD_PARTY_LICENSES_PATH = resolve(workspaceRoot, 'packages/splat-transform/THIRD_PARTY_LICENSES.txt');

function publishPackages({ planOnly = false, githubOutput = process.env.GITHUB_OUTPUT } = {}) {
    const packages = listWorkspacePackages('@manycore/*').filter(pkg => !pkg.private);
    const splatTransform = packages.find(pkg => pkg.name === SPLAT_TRANSFORM_NAME);

    // Native platform packages stay at 0.0.0 in source control and inherit the CLI version at publish time.
    const releasePackages = packages.map(pkg => {
        const native = isNativePackage(pkg.name);

        if (native && !splatTransform) {
            throw new Error(`Missing workspace package: ${SPLAT_TRANSFORM_NAME}`);
        }

        const version = native ? splatTransform.version : pkg.version;

        return { ...pkg, version, native, ...getReleaseConfig(version) };
    });

    const pendingPackages = releasePackages.filter(pkg => !isPublished(pkg));
    const nativePackages = pendingPackages.filter(pkg => pkg.native);

    logPublishPlan(pendingPackages, nativePackages);

    if (planOnly) {
        if (githubOutput) {
            appendFileSync(githubOutput, `needs_native=${nativePackages.length > 0}\n`, 'utf8');
        }
        return pendingPackages;
    }

    // Verify every required native binary before building or publishing any package.
    for (const pkg of nativePackages) {
        prepareNativePackage(pkg);
    }

    if (pendingPackages.length === 0) {
        return [];
    }

    const catalogs = resolveCatalogs();
    const publishedPackages = [];

    // Publish native dependencies first so the CLI never points to unpublished platform versions.
    pendingPackages.sort((left, right) => Number(right.native) - Number(left.native));

    for (const pkg of pendingPackages) {
        publishSinglePackage(pkg, catalogs);
        publishedPackages.push({ name: pkg.name, version: pkg.version });
    }

    if (publishedPackages.length > 0) {
        console.log('published:');
        for (const pkg of publishedPackages) {
            console.log(`\t${pkg.name}@${pkg.version}`);
        }
    }

    return publishedPackages;
}

function isNativePackage(name) {
    return name.startsWith(`${SPLAT_TRANSFORM_NAME}-`);
}

function isPublished(pkg) {
    const result = runNpm(['view', `${pkg.name}@${pkg.version}`, 'version', '--json', `--registry=${NPM_REGISTRY}`], {
        encoding: 'utf8',
        stdio: 'pipe',
    });

    if (result.status === 0 && !result.error) {
        return true;
    }

    const errorCode = parseNpmErrorCode(result.stdout) ?? parseNpmErrorCode(result.stderr);

    if (errorCode === 'E404') {
        return false;
    }

    throw new Error(
        `Unable to check npm publish status for ${pkg.name}@${pkg.version}${errorCode ? ` (${errorCode})` : ''}.`,
        result.error ? { cause: result.error } : undefined,
    );
}

function parseNpmErrorCode(output) {
    if (!output) {
        return undefined;
    }

    try {
        return JSON.parse(output).error?.code;
    } catch {
        return undefined;
    }
}

function prepareNativePackage(pkg) {
    const isWindows = pkg.name.includes('-win32-');
    const executablePath = join(pkg.path, isWindows ? 'splat-transform.exe' : 'splat-transform');
    const stat = statSync(executablePath, { throwIfNoEntry: false });

    if (!stat?.isFile() || stat.size === 0) {
        throw new Error(`Missing or empty native artifact: ${executablePath}`);
    }

    if (isWindows) {
        const agilityDllPath = join(pkg.path, 'D3D12', 'D3D12Core.dll');
        const agilityStat = statSync(agilityDllPath, { throwIfNoEntry: false });
        if (!agilityStat?.isFile() || agilityStat.size === 0) {
            throw new Error(`Missing or empty D3D12 Agility SDK artifact: ${agilityDllPath}`);
        }
    }

    // GitHub Actions artifact downloads do not preserve Unix executable mode bits.
    if (!isWindows) {
        chmodSync(executablePath, 0o755);
    }

    copyFileSync(THIRD_PARTY_LICENSES_PATH, join(pkg.path, 'THIRD_PARTY_LICENSES.txt'));
}

function publishSinglePackage(pkg, catalogs) {
    const cwd = pkg.path;
    const packageJsonPath = join(cwd, 'package.json');
    const licenseTargetPath = join(cwd, 'LICENSE');
    const originalPackageJson = readFileSync(packageJsonPath, 'utf8');
    const hadExistingLicense = existsSync(licenseTargetPath);

    const packageJson = JSON.parse(originalPackageJson);
    const hasHiddenBuild = Boolean(packageJson.scripts?.['.build']);
    const hasBuildScript = hasHiddenBuild || Boolean(packageJson.scripts?.build);

    if (hasHiddenBuild) {
        // pnpm forbids invoking hidden "." scripts directly outside another pnpm script.
        packageJson.scripts.build = 'pnpm run .build';
    }

    packageJson.version = pkg.version;

    if (pkg.name === SPLAT_TRANSFORM_NAME && packageJson.optionalDependencies) {
        for (const depName of Object.keys(packageJson.optionalDependencies)) {
            if (isNativePackage(depName)) {
                packageJson.optionalDependencies[depName] = pkg.version;
            }
        }
    }

    try {
        copyFileSync(ROOT_LICENSE_PATH, licenseTargetPath);
        writeFileSync(packageJsonPath, `${JSON.stringify(packageJson, undefined, 2)}\n`, 'utf8');

        if (hasBuildScript) {
            execPnpm(['run', 'build'], { cwd });
        }

        delete packageJson.scripts;
        delete packageJson.devDependencies;
        applyCatalogs(packageJson, ['dependencies', 'peerDependencies', 'optionalDependencies'], catalogs);
        writeFileSync(packageJsonPath, `${JSON.stringify(packageJson, undefined, 2)}\n`, 'utf8');

        const publishArgs = ['publish', '--access', 'public'];
        if (pkg.prerelease) {
            publishArgs.push('--tag', pkg.distTag);
        }

        execNpm(publishArgs, { cwd });
    } finally {
        writeFileSync(packageJsonPath, originalPackageJson, 'utf8');

        if (!hadExistingLicense) {
            rmSync(licenseTargetPath, { force: true });
        }
    }
}

function logPublishPlan(pendingPackages, nativePackages) {
    console.log('Pending packages:');

    if (pendingPackages.length === 0) {
        console.log('\t(none)');
    } else {
        for (const pkg of pendingPackages) {
            console.log(`\t${pkg.name}@${pkg.version}`);
        }
    }

    console.log(`Native artifacts required: ${nativePackages.length > 0}`);
}

await runCli(() => {
    const args = process.argv.slice(2);

    if (args.length > 1 || (args.length === 1 && args[0] !== '--plan')) {
        const error = new Error('Usage: node scripts/publish-packages.mjs [--plan]');
        error.exitCode = 1;
        throw error;
    }

    publishPackages({ planOnly: args[0] === '--plan' });
});
