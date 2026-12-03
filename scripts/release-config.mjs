import semver from 'semver';
import { runCli } from './lib/process.mjs';
import { isMainModule } from './lib/workspace.mjs';

const PRERELEASE_CHANNELS = new Set(['alpha', 'beta', 'rc']);

export function getReleaseConfig(version, makeLatest = false) {
    const parsed = semver.parse(version);

    if (!parsed) {
        throw new Error(`Invalid package version: ${version}`);
    }

    const prerelease = parsed.prerelease.length > 0;
    const distTag = prerelease ? String(parsed.prerelease[0]) : 'latest';

    if (prerelease && !PRERELEASE_CHANNELS.has(distTag)) {
        throw new Error(`Unsupported prerelease channel in ${version}; expected alpha, beta, or rc.`);
    }

    return {
        distTag,
        prerelease,
        makeLatest: !prerelease && makeLatest,
    };
}

if (isMainModule(import.meta.url)) {
    await runCli(() => {
        const [version, makeLatest = 'false'] = process.argv.slice(2);

        if (!version || (makeLatest !== 'true' && makeLatest !== 'false')) {
            const error = new Error('Usage: node scripts/release-config.mjs <version> [true|false]');
            error.exitCode = 1;
            throw error;
        }

        const config = getReleaseConfig(version, makeLatest === 'true');
        process.stdout.write(`${config.distTag}|${config.prerelease}|${config.makeLatest}\n`);
    });
}
