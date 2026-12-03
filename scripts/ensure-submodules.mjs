import { existsSync } from 'node:fs';
import { resolve } from 'node:path';
import { execCommand, runCli, runCommand } from './lib/process.mjs';
import { isMainModule, workspaceRoot } from './lib/workspace.mjs';

export function ensureSubmodules({ skip = process.env.AHOLO_SKIP_SUBMODULE_UPDATE === '1' } = {}) {
    if (skip) {
        console.log('[submodules] Skipping because AHOLO_SKIP_SUBMODULE_UPDATE=1.');
        return;
    }

    if (!existsSync(resolve(workspaceRoot, '.git')) || !existsSync(resolve(workspaceRoot, '.gitmodules'))) {
        console.log('[submodules] Skipping submodule check (no Git checkout or .gitmodules).');
        return;
    }

    const env = createGitEnv();
    const unrecorded = listSubmodulePaths(env).filter(submodulePath =>
        hasUnrecordedSubmoduleCommit(submodulePath, env),
    );

    if (unrecorded.length > 0) {
        console.log('[submodules] Skipping update because these submodules have unrecorded commits:');

        for (const submodule of unrecorded) {
            console.log(`  - ${submodule}`);
        }

        console.log('[submodules] Run git add <path> first if the parent repo should record these commits.');
        return;
    }

    execCommand('git', ['submodule', 'update', '--init', '--recursive'], {
        cwd: workspaceRoot,
        env,
        label: 'git submodule update --init --recursive',
    });

    console.log('[submodules] Ready.');
}

function listSubmodulePaths(env) {
    const result = execCommand('git', ['config', '--file', '.gitmodules', '--get-regexp', '^submodule\\..*\\.path$'], {
        cwd: workspaceRoot,
        encoding: 'utf8',
        env,
        stdio: 'pipe',
    });

    return result.stdout
        .split(/\r?\n/)
        .filter(Boolean)
        .map(line => line.replace(/^submodule\..*\.path\s+/, ''));
}

function hasUnrecordedSubmoduleCommit(submodulePath, env) {
    const result = runCommand('git', ['diff', '--quiet', '--ignore-submodules=dirty', '--', submodulePath], {
        cwd: workspaceRoot,
        encoding: 'utf8',
        env,
        stdio: 'pipe',
    });

    if (result.status === 0) {
        return false;
    }

    if (result.status === 1) {
        return true;
    }

    const detail = [result.error?.message, result.stderr?.trim()].filter(Boolean).join('\n');
    const error = new Error(
        `[submodules] Unable to inspect submodule status: ${submodulePath}${detail ? `\n${detail}` : ''}`,
    );

    error.exitCode = result.status ?? 1;
    throw error;
}

function createGitEnv() {
    const env = { ...process.env };
    const windowsOpenSsh = 'C:\\Windows\\System32\\OpenSSH\\ssh.exe';

    if (process.platform === 'win32' && !env.GIT_SSH_COMMAND && existsSync(windowsOpenSsh)) {
        env.GIT_SSH_COMMAND = windowsOpenSsh.replaceAll('\\', '/');
    }

    return env;
}

if (isMainModule(import.meta.url)) {
    await runCli(() => ensureSubmodules());
}
