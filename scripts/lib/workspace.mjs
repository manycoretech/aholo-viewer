import { existsSync, readdirSync, readFileSync } from 'node:fs';
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { dirname, isAbsolute, relative, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

export const workspaceRoot = resolve(import.meta.dirname, '../..');

export function isMainModule(metaUrl, argv1 = process.argv[1]) {
    return Boolean(argv1 && metaUrl === pathToFileURL(resolve(argv1)).href);
}

export function toPosixPath(value) {
    return value.replaceAll('\\', '/');
}

export function formatWorkspacePath(filePath) {
    return toPosixPath(relative(workspaceRoot, resolve(filePath)));
}

export function isInsideDir(parent, child) {
    const relativePath = relative(resolve(parent), resolve(child));

    return (
        relativePath === '' || (Boolean(relativePath) && !relativePath.startsWith('..') && !isAbsolute(relativePath))
    );
}

export function resolvePackageRoot(packageRootArg = process.argv[2]) {
    const packageRoot = resolve(process.cwd(), packageRootArg ?? '.');

    if (!isInsideDir(workspaceRoot, packageRoot)) {
        throw new Error(`Package root must stay inside workspace: ${packageRoot}`);
    }

    if (!existsSync(resolve(packageRoot, 'package.json'))) {
        throw new Error(`Package root is missing package.json: ${packageRoot}`);
    }

    return packageRoot;
}

export function readJsonFile(filePath, label = 'JSON') {
    try {
        return JSON.parse(readFileSync(filePath, 'utf8'));
    } catch (error) {
        throw new Error(`Unable to read ${label} at ${formatWorkspacePath(filePath)}.`, { cause: error });
    }
}

export function readPackageJson(packageRoot) {
    return readJsonFile(resolve(packageRoot, 'package.json'), 'package metadata');
}

export function listFiles(directory, options = {}) {
    if (!existsSync(directory)) {
        return [];
    }

    const skipDirectories = new Set(options.skipDirectories ?? []);
    const files = [];

    function walk(currentDir) {
        for (const entry of readdirSync(currentDir, { withFileTypes: true })) {
            const entryPath = resolve(currentDir, entry.name);

            if (entry.isDirectory()) {
                if (!skipDirectories.has(entry.name)) {
                    walk(entryPath);
                }
                continue;
            }

            if (entry.isFile()) {
                files.push(entryPath);
            }
        }
    }

    walk(directory);
    return files;
}

export async function writeFileIfChanged(filePath, content) {
    try {
        if ((await readFile(filePath, 'utf8')) === content) {
            return false;
        }
    } catch (error) {
        if (error?.code !== 'ENOENT') {
            throw error;
        }
    }

    await mkdir(dirname(filePath), { recursive: true });
    await writeFile(filePath, content, 'utf8');
    return true;
}

export function readWebsiteLocales() {
    const localeSourcePath = resolve(workspaceRoot, 'website/src/i18n/locales.ts');
    const source = readFileSync(localeSourcePath, 'utf8');
    const locales = [...source.matchAll(/code:\s*["']([^"']+)["']/g)].map(match => match[1]);

    if (locales.length === 0) {
        throw new Error(`Unable to read website locales from ${formatWorkspacePath(localeSourcePath)}.`);
    }

    return locales;
}

export function readApiManifest() {
    const manifestJsonPath = resolve(workspaceRoot, 'website/.generated/api/manifest.json');

    if (!existsSync(manifestJsonPath)) {
        throw new Error(`API manifest not found at ${formatWorkspacePath(manifestJsonPath)}. Run pnpm docs:api first.`);
    }

    return readJsonFile(manifestJsonPath, 'API manifest');
}
