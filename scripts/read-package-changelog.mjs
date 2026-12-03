import { existsSync, readFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { listWorkspacePackages, runCli } from './lib/process.mjs';
import { formatWorkspacePath, readPackageJson } from './lib/workspace.mjs';

function readPackageChangelog(packageName, versionArg) {
    const packageInfo = listWorkspacePackages('@manycore/*').find(item => item.name === packageName);

    if (!packageInfo) {
        throw new Error(`Unknown workspace package: ${packageName}`);
    }

    const packageRoot = resolve(packageInfo.path);
    const packageVersion = versionArg ?? readPackageJson(packageRoot).version;

    if (typeof packageVersion !== 'string' || packageVersion.trim() === '') {
        throw new Error(`Missing package version for ${formatWorkspacePath(packageRoot)}.`);
    }

    const changelogPath = resolve(packageRoot, 'CHANGELOG.md');

    if (!existsSync(changelogPath)) {
        throw new Error(`Missing CHANGELOG.md for ${formatWorkspacePath(packageRoot)}.`);
    }

    return extractChangelogSection(
        readFileSync(changelogPath, 'utf8'),
        packageVersion,
        formatWorkspacePath(changelogPath),
    );
}

function extractChangelogSection(changelog, version, changelogLabel) {
    const headingPattern = new RegExp(`^##\\s+\\[?${escapeRegExp(version)}\\]?(?:\\s.*)?$`, 'm');
    const match = headingPattern.exec(changelog);

    if (!match) {
        throw new Error(`Missing ${version} section in ${changelogLabel}.`);
    }

    const rest = changelog.slice(match.index + match[0].length);
    const nextHeading = /^##\s+/m.exec(rest);
    const body = (nextHeading ? rest.slice(0, nextHeading.index) : rest).trim();

    if (!body) {
        throw new Error(`Empty ${version} section in ${changelogLabel}.`);
    }

    return body;
}

function escapeRegExp(value) {
    return value.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}

await runCli(() => {
    const [packageName, versionArg] = process.argv.slice(2);

    if (!packageName) {
        const error = new Error('Usage: node scripts/read-package-changelog.mjs <package-name> [version]');
        error.exitCode = 1;
        throw error;
    }

    process.stdout.write(readPackageChangelog(packageName, versionArg));
});
