import { existsSync, readdirSync, readFileSync, statSync } from 'node:fs';
import { dirname, extname, join, resolve } from 'node:path';
import {
    createApiSymbolIndex,
    isExternalHref,
    isLocalHref,
    parseFrontmatter,
    parseMarkdownTarget,
    resolveApiSymbol,
    splitHref,
    stripCodeFromMarkdown,
} from './lib/markdown.mjs';
import { runCli } from './lib/process.mjs';
import {
    formatWorkspacePath,
    isInsideDir,
    listFiles,
    readApiManifest,
    readJsonFile,
    readWebsiteLocales,
    workspaceRoot,
} from './lib/workspace.mjs';

const manualRoot = resolve(workspaceRoot, 'website/src/content/manual');
const manualAssetRoot = join(manualRoot, 'assets');
const examplesRoot = resolve(workspaceRoot, 'website/src/content/examples');

const IMAGE_EXTENSIONS = new Set(['.gif', '.jpg', '.jpeg', '.png', '.svg', '.webp']);
const BANNED_INTERNAL_LINK_PATTERN = /(?:https?:\/\/go\.|go\.\/|cf\.qunhequnhe|pages\/viewpage|display\/EGS)/i;
const IMAGE_PATTERN = /!\[[^\]]*]\(([^)]+)\)/g;
const MARKDOWN_LINK_PATTERN = /(^|[^!])\[[^\]]*]\(([^)]+)\)/g;
const HTML_HREF_PATTERN = /\bhref=(["'])([^"']+)\1/g;

function checkContent() {
    const errors = [];
    const locales = readWebsiteLocales();
    const symbolIndex = createApiSymbolIndex(readApiManifest());

    checkManualContent(locales, symbolIndex, errors);
    checkExamples(locales, errors);
    checkBannedLinks(errors);

    if (errors.length > 0) {
        const details = errors.map(error => `- ${error}`).join('\n');
        const failure = new Error(`[content-check] Found ${errors.length} issue(s):\n${details}`);

        failure.exitCode = 1;
        throw failure;
    }

    console.log(`[content-check] OK: ${locales.length} locales, manual pages, examples, links, and assets verified.`);
}

function checkManualContent(locales, symbolIndex, errors) {
    const slugsByLocale = new Map();
    const usedAssets = new Set();

    for (const locale of locales) {
        const localeDir = join(manualRoot, locale);

        if (!existsSync(localeDir)) {
            errors.push(`Missing manual locale directory: ${formatWorkspacePath(localeDir)}`);
            continue;
        }

        const slugs = new Set();

        for (const fileName of readdirSync(localeDir)
            .filter(file => file.endsWith('.md'))
            .sort()) {
            const slug = fileName.replace(/\.md$/, '');
            const filePath = join(localeDir, fileName);
            const content = readFileSync(filePath, 'utf8');

            slugs.add(slug);
            validateManualPage(filePath, localeDir, content, symbolIndex, usedAssets, errors);
        }

        slugsByLocale.set(locale, slugs);
    }

    const baseLocale = locales[0];
    const baseSlugs = slugsByLocale.get(baseLocale);

    if (baseSlugs) {
        for (const locale of locales.slice(1)) {
            const localizedSlugs = slugsByLocale.get(locale);

            if (!localizedSlugs) {
                continue;
            }

            for (const slug of baseSlugs) {
                if (!localizedSlugs.has(slug)) {
                    errors.push(`Manual page "${slug}" exists in ${baseLocale} but is missing in ${locale}.`);
                }
            }

            for (const slug of localizedSlugs) {
                if (!baseSlugs.has(slug)) {
                    errors.push(`Manual page "${slug}" exists in ${locale} but is missing in ${baseLocale}.`);
                }
            }
        }
    }

    for (const assetPath of listFiles(manualAssetRoot).filter(isImageFile)) {
        const normalized = resolve(assetPath);

        if (!usedAssets.has(normalized)) {
            errors.push(`Unreferenced manual image: ${formatWorkspacePath(assetPath)}`);
        }
    }
}

function validateManualPage(filePath, localeDir, content, symbolIndex, usedAssets, errors) {
    const label = formatWorkspacePath(filePath);
    const { frontmatter, body, unterminated } = parseFrontmatter(content);

    if (unterminated) {
        errors.push(`Manual page has unterminated frontmatter: ${label}`);
    }

    if (!frontmatter.title) {
        errors.push(`Manual page is missing frontmatter title: ${label}`);
    }

    if (!frontmatter.description) {
        errors.push(`Manual page is missing frontmatter description: ${label}`);
    }

    if (!Number.isFinite(Number(frontmatter.order))) {
        errors.push(`Manual page is missing numeric frontmatter order: ${label}`);
    }

    if (body.trim() === '') {
        errors.push(`Manual page has no body content: ${label}`);
    }

    const prose = stripCodeFromMarkdown(body);

    for (const match of prose.matchAll(IMAGE_PATTERN)) {
        validateManualImage(match[1], filePath, usedAssets, errors);
    }

    for (const rawTarget of collectLinkTargets(prose)) {
        validateManualLink(rawTarget, filePath, localeDir, symbolIndex, errors);
    }
}

function validateManualImage(rawTarget, filePath, usedAssets, errors) {
    const target = parseMarkdownTarget(rawTarget);

    if (!target || isExternalHref(target.href)) {
        return;
    }

    const label = formatWorkspacePath(filePath);

    if (target.href.startsWith('/manual/')) {
        errors.push(`Manual image should use a local relative path: ${target.href} (${label})`);
        return;
    }

    if (!isLocalHref(target.href)) {
        return;
    }

    const { pathname } = splitHref(target.href);
    const imagePath = resolve(dirname(filePath), decodeURIComponent(pathname));

    if (!isInsideDir(manualAssetRoot, imagePath)) {
        errors.push(`Manual image must live under website/src/content/manual/assets: ${target.href} (${label})`);
        return;
    }

    usedAssets.add(imagePath);

    if (!existsSync(imagePath)) {
        errors.push(`Manual image is missing: ${target.href} (${label})`);
        return;
    }

    if (!isImageFile(imagePath)) {
        errors.push(`Manual image reference is not an image file: ${target.href} (${label})`);
    }
}

function validateManualLink(rawTarget, filePath, localeDir, symbolIndex, errors) {
    const target = parseMarkdownTarget(rawTarget);

    if (!target) {
        return;
    }

    const label = formatWorkspacePath(filePath);
    const { pathname } = splitHref(target.href);

    if (pathname.startsWith('api:')) {
        const resolved = resolveApiSymbol(symbolIndex, pathname.slice('api:'.length));

        if (resolved.status === 'empty') {
            errors.push(`Manual API link is missing a symbol: ${rawTarget} (${label})`);
        } else if (resolved.status === 'missing') {
            errors.push(`Manual API link target not found: ${rawTarget} (${label})`);
        } else if (resolved.status === 'ambiguous') {
            errors.push(`Manual API link target is ambiguous (use Namespace.Symbol): ${rawTarget} (${label})`);
        }

        return;
    }

    if (!isLocalHref(target.href) || extname(pathname).toLowerCase() !== '.md') {
        return;
    }

    const linkedPath = resolve(dirname(filePath), decodeURIComponent(pathname));

    if (!isInsideDir(localeDir, linkedPath)) {
        errors.push(`Manual Markdown link must point inside its locale directory: ${rawTarget} (${label})`);
        return;
    }

    if (!existsSync(linkedPath)) {
        errors.push(`Manual page link is missing: ${rawTarget} (${label})`);
    }
}

function checkExamples(locales, errors) {
    if (!existsSync(examplesRoot)) {
        errors.push(`Missing examples directory: ${formatWorkspacePath(examplesRoot)}`);
        return;
    }

    const files = readdirSync(examplesRoot);
    const jsonSlugs = new Set(files.filter(file => file.endsWith('.json')).map(file => file.replace(/\.json$/, '')));
    const tsSlugs = new Set(files.filter(file => file.endsWith('.ts')).map(file => file.replace(/\.ts$/, '')));

    for (const slug of [...jsonSlugs].sort()) {
        if (!tsSlugs.has(slug)) {
            errors.push(`Example metadata is missing TypeScript source: ${slug}.json`);
        }

        const filePath = join(examplesRoot, `${slug}.json`);
        let metadata;

        try {
            metadata = readJsonFile(filePath, 'example metadata');
        } catch (error) {
            errors.push(error.message);
            continue;
        }

        for (const locale of locales) {
            if (!metadata.title?.[locale]) {
                errors.push(`Example "${slug}" is missing title for ${locale}.`);
            }
        }
    }

    for (const slug of [...tsSlugs].sort()) {
        if (!jsonSlugs.has(slug)) {
            errors.push(`Example TypeScript source is missing JSON metadata: ${slug}.ts`);
        }
    }
}

function checkBannedLinks(errors) {
    const scanTargets = [
        resolve(workspaceRoot, 'README.md'),
        resolve(workspaceRoot, 'docs'),
        resolve(workspaceRoot, 'packages'),
        resolve(workspaceRoot, 'website/src/content'),
    ];

    for (const target of scanTargets) {
        const stat = statSync(target, { throwIfNoEntry: false });

        if (!stat) {
            continue;
        }

        const files = stat.isDirectory()
            ? listFiles(target, { skipDirectories: ['build', 'dist', 'node_modules'] })
            : [target];

        for (const filePath of files) {
            if (!['.md', '.mdx'].includes(extname(filePath).toLowerCase())) {
                continue;
            }

            if (BANNED_INTERNAL_LINK_PATTERN.test(readFileSync(filePath, 'utf8'))) {
                errors.push(`Content contains an internal or invalid link: ${formatWorkspacePath(filePath)}`);
            }
        }
    }
}

function collectLinkTargets(markdown) {
    const targets = [];

    for (const match of markdown.matchAll(MARKDOWN_LINK_PATTERN)) {
        targets.push(match[2]);
    }

    for (const match of markdown.matchAll(HTML_HREF_PATTERN)) {
        targets.push(match[2]);
    }

    return targets;
}

function isImageFile(filePath) {
    return IMAGE_EXTENSIONS.has(extname(filePath).toLowerCase());
}

await runCli(() => checkContent());
