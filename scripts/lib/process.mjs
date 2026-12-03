import { spawnSync } from 'node:child_process';
import { existsSync } from 'node:fs';
import { basename } from 'node:path';
import { workspaceRoot } from './workspace.mjs';

export function runCommand(command, args, options = {}) {
    return spawnSync(command, args, {
        cwd: options.cwd ?? workspaceRoot,
        encoding: options.encoding,
        env: options.env ?? process.env,
        shell: options.shell ?? false,
        stdio: options.stdio ?? 'inherit',
    });
}

export function execCommand(command, args, options = {}) {
    const result = runCommand(command, args, options);

    if (result.status === 0 && !result.error) {
        return result;
    }

    const cwd = options.cwd ?? workspaceRoot;
    const label = options.label ?? [command, ...args].join(' ');
    const stderr = typeof result.stderr === 'string' ? result.stderr.trim() : result.stderr?.toString('utf8').trim();
    const details = [result.error?.message, stderr].filter(Boolean).join('\n');
    const message = details
        ? `[scripts] Command failed in ${cwd}: ${label}\n${details}`
        : `[scripts] Command failed in ${cwd}: ${label}`;
    const error = new Error(message, result.error ? { cause: result.error } : undefined);

    error.exitCode = result.status ?? 1;
    error.result = result;
    throw error;
}

export function runPnpm(args, options = {}) {
    const invocation = resolvePnpmInvocation(args);

    return runCommand(invocation.command, invocation.args, {
        ...options,
        label: options.label ?? `pnpm ${args.join(' ')}`,
        shell: false,
    });
}

export function execPnpm(args, options = {}) {
    const invocation = resolvePnpmInvocation(args);

    return execCommand(invocation.command, invocation.args, {
        ...options,
        label: options.label ?? `pnpm ${args.join(' ')}`,
        shell: false,
    });
}

export function runNpm(args, options = {}) {
    const invocation = resolveWindowsCmdInvocation('npm', args);

    return runCommand(invocation.command, invocation.args, {
        ...options,
        label: options.label ?? `npm ${args.join(' ')}`,
        shell: false,
    });
}

export function execNpm(args, options = {}) {
    const invocation = resolveWindowsCmdInvocation('npm', args);

    return execCommand(invocation.command, invocation.args, {
        ...options,
        label: options.label ?? `npm ${args.join(' ')}`,
        shell: false,
    });
}

export function listWorkspacePackages(filter = '@manycore/*') {
    const result = execPnpm(['list', `--filter=${filter}`, '-r', '--depth', '-1', '--json'], {
        encoding: 'utf8',
        stdio: 'pipe',
    });

    return JSON.parse(result.stdout);
}

export async function runCli(main) {
    try {
        await main();
    } catch (error) {
        if (error instanceof Error && typeof error.exitCode === 'number') {
            console.error(error.message);
            process.exitCode = error.exitCode;
            return;
        }

        console.error(error);
        process.exitCode = 1;
    }
}

function resolvePnpmInvocation(args) {
    const npmExecPath = process.env.npm_execpath;

    if (npmExecPath && existsSync(npmExecPath)) {
        const lowerName = basename(npmExecPath).toLowerCase();

        if (lowerName.includes('pnpm')) {
            if (lowerName.endsWith('.js') || lowerName.endsWith('.cjs') || lowerName.endsWith('.mjs')) {
                return { command: process.execPath, args: [npmExecPath, ...args] };
            }

            if (process.platform !== 'win32' || lowerName.endsWith('.exe')) {
                return { command: npmExecPath, args };
            }
        }
    }

    return resolveWindowsCmdInvocation('pnpm', args);
}

function resolveWindowsCmdInvocation(binName, args) {
    if (process.platform === 'win32') {
        const comspec = process.env.ComSpec || 'cmd.exe';
        return { command: comspec, args: ['/d', '/s', '/c', `${binName}.cmd`, ...args] };
    }

    return { command: binName, args };
}
