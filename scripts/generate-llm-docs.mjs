import { existsSync } from 'node:fs';
import { mkdir, readdir, readFile, rm, writeFile } from 'node:fs/promises';
import { dirname, extname, posix, relative, resolve } from 'node:path';
import { htmlToMarkdown } from './docs/html-to-markdown.mjs';
import { createApiSymbolIndex, parseFrontmatter, resolveApiSymbol, splitHref } from './lib/markdown.mjs';
import { runCli } from './lib/process.mjs';
import { readApiManifest, toPosixPath, workspaceRoot } from './lib/workspace.mjs';

const LOCALE = 'en-US';
const manualSourceDir = resolve(workspaceRoot, 'website/src/content/manual', LOCALE);
const examplesSourceDir = resolve(workspaceRoot, 'website/src/content/examples');
const generatedApiLocaleDir = resolve(workspaceRoot, 'website/.generated/api', LOCALE);
const websiteDistRoot = resolve(workspaceRoot, 'website/dist');
const llmRoot = resolve(websiteDistRoot, 'llm');
const llmsTxtPath = resolve(websiteDistRoot, 'llms.txt');

async function generateLlmDocs() {
    const apiManifest = existsSync(resolve(workspaceRoot, 'website/.generated/api/manifest.json'))
        ? readApiManifest()
        : undefined;
    const symbolIndex = createApiSymbolIndex(apiManifest);

    await rm(llmRoot, { recursive: true, force: true });
    await mkdir(llmRoot, { recursive: true });

    const [manualEntries, apiEntries, exampleEntries] = await Promise.all([
        emitManual(symbolIndex),
        emitApi(apiManifest),
        emitExamples(),
    ]);

    await Promise.all([
        writeFile(resolve(llmRoot, 'index.md'), renderRootIndex(manualEntries, apiEntries, exampleEntries)),
        writeFile(resolve(llmRoot, 'README.md'), renderReadme()),
        writeFile(llmsTxtPath, renderLlmsTxt(manualEntries, apiEntries, exampleEntries)),
    ]);

    console.log(
        `[llm-docs] Wrote markdown corpus and /llms.txt: ` +
            `${manualEntries.length} manual, ${apiEntries.length} api, ${exampleEntries.length} example files.`,
    );
}

// ---------- Manual ----------

async function emitManual(symbolIndex) {
    if (!existsSync(manualSourceDir)) {
        return [];
    }

    const fileNames = (await readdir(manualSourceDir, { withFileTypes: true }))
        .filter(entry => entry.isFile() && extname(entry.name) === '.md')
        .map(entry => entry.name);

    const entries = await Promise.all(
        fileNames.map(async fileName => {
            const sourcePath = resolve(manualSourceDir, fileName);
            const source = await readFile(sourcePath, 'utf8');
            const { frontmatter, body } = parseFrontmatter(source);
            const slug = fileName.replace(/\.md$/, '');
            const title = nonEmptyString(frontmatter.title) ?? slug;
            const description = nonEmptyString(frontmatter.description) ?? '';
            const order = finiteNumber(frontmatter.order) ?? 0;
            const rewrittenBody = rewriteManualBody(body, sourcePath, symbolIndex);

            await writeMarkdown(
                resolve(llmRoot, 'manual', `${slug}.md`),
                renderManualMarkdown(title, description, rewrittenBody),
            );

            return { slug, title, description, order };
        }),
    );

    entries.sort((left, right) => left.order - right.order || left.slug.localeCompare(right.slug));
    await writeMarkdown(resolve(llmRoot, 'manual', 'index.md'), renderManualIndex(entries));

    return entries;
}

function renderManualMarkdown(title, description, body) {
    const sections = [`# ${title}`];

    if (description && description !== title) {
        sections.push(`> ${description}`);
    }

    sections.push(body.trim());
    return `${sections.join('\n\n')}\n`;
}

function renderManualIndex(entries) {
    const lines = [
        '# Manual',
        '',
        '> Full product manual. Read `getting-started.md` then `basic-concepts.md` before using the SDK.',
        '',
    ];

    for (const entry of entries) {
        const suffix = entry.description && entry.description !== entry.title ? ` — ${entry.description}` : '';
        lines.push(`- [${entry.title}](./${entry.slug}.md)${suffix}`);
    }

    return `${lines.join('\n')}\n`;
}

function rewriteManualBody(body, sourcePath, symbolIndex) {
    const llmManualDir = resolve(llmRoot, 'manual');
    const withRewrittenLinks = body.replace(
        /(^|[^!])(\[[^\]]*]\()([^)\s]+)([^)]*\))/g,
        (match, prefix, opening, href, closing) => {
            const rewritten = rewriteManualHref(href, symbolIndex);
            return rewritten ? `${prefix}${opening}${rewritten}${closing}` : match;
        },
    );

    return withRewrittenLinks.replace(/(!\[[^\]]*]\()([^)\s]+)([^)]*\))/g, (match, opening, href, closing) => {
        if (/^(?:https?:\/\/|\/)/.test(href)) {
            return match;
        }

        const { pathname, trailing } = splitHref(href);
        const resolvedImage = resolve(dirname(sourcePath), decodeURIComponent(pathname));
        const relativePath = toPosixPath(relative(llmManualDir, resolvedImage));

        return `${opening}${relativePath}${trailing}${closing}`;
    });
}

function rewriteManualHref(href, symbolIndex) {
    if (!href || /^(?:https?:\/\/|#)/.test(href)) {
        return undefined;
    }

    if (href.startsWith('api:')) {
        const { pathname, trailing } = splitHref(href);
        const resolved = resolveApiSymbol(symbolIndex, pathname.slice('api:'.length));

        return resolved.status === 'ok' ? `../api/${resolved.entry.slug}.md${trailing}` : undefined;
    }

    const crossSection = href.match(
        new RegExp(`^(?:\\.\\.\\/\\.\\.\\/|\\/${LOCALE}\\/)(examples|api|manual)\\/([^?#]*?)\\/?([?#].*)?$`),
    );

    if (crossSection) {
        const [, section, slug, trailing = ''] = crossSection;
        const cleanSlug = slug.replace(/\/$/, '');
        return `../${section}/${cleanSlug === '' ? 'index' : cleanSlug}.md${trailing}`;
    }

    return undefined;
}

// ---------- API ----------

async function emitApi(apiManifest) {
    if (!apiManifest || !existsSync(generatedApiLocaleDir)) {
        return [];
    }

    const entries = [];
    const writeTasks = [];

    for (const entry of apiManifest.entries ?? []) {
        const sourcePath = resolve(generatedApiLocaleDir, `${entry.slug}.html`);

        if (!existsSync(sourcePath)) {
            continue;
        }

        entries.push(entry);
        writeTasks.push(
            (async () => {
                const html = await readFile(sourcePath, 'utf8');
                const body = htmlToMarkdown(html, {
                    rewriteLink: href => rewriteApiHref(href, entry.slug),
                });
                const markdown = renderApiMarkdown(entry, body);

                await writeMarkdown(resolve(llmRoot, 'api', `${entry.slug}.md`), markdown);
            })(),
        );
    }

    await Promise.all(writeTasks);
    await writeMarkdown(resolve(llmRoot, 'api', 'index.md'), renderApiIndex(entries));

    return entries;
}

function renderApiMarkdown(entry, body) {
    const sections = [];

    sections.push(entry.signature ? `# ${entry.title}\n\n\`\`\`ts\n${entry.signature}\n\`\`\`` : `# ${entry.title}`);

    const meta = renderApiMeta(entry);

    if (meta) {
        sections.push(meta);
    }

    const trimmedBody = body.trim();
    const firstParagraph = trimmedBody.split(/\n\n/)[0] ?? '';

    if (entry.description && normalizeWhitespace(firstParagraph) !== normalizeWhitespace(entry.description)) {
        sections.push(`> ${entry.description}`);
    }

    if (trimmedBody) {
        sections.push(trimmedBody);
    }

    return `${sections.join('\n\n')}\n`;
}

function renderApiMeta(entry) {
    const segments = [];

    if (entry.categoryLabel) {
        segments.push(`Category: \`${entry.categoryLabel}\``);
    }

    if (entry.namespaceLabel && entry.namespaceLabel !== entry.categoryLabel) {
        segments.push(`Namespace: \`${entry.namespaceLabel}\``);
    }

    if (entry.kindLabel) {
        segments.push(`Kind: \`${entry.kindLabel}\``);
    }

    return segments.join(' · ');
}

function renderApiIndex(entries) {
    const grouped = new Map();

    for (const entry of entries) {
        const categoryLabel = entry.categoryLabel ?? 'Misc';
        const namespaceLabel = entry.namespaceLabel ?? categoryLabel;
        const key = `${categoryLabel}::${namespaceLabel}`;

        if (!grouped.has(key)) {
            grouped.set(key, { categoryLabel, namespaceLabel, entries: [] });
        }

        grouped.get(key).entries.push(entry);
    }

    const lines = [
        '# API Reference',
        '',
        '> Generated from TypeDoc, grouped by namespace. Each `.md` file corresponds to one exported symbol.',
        '',
    ];

    let lastCategory;

    for (const group of grouped.values()) {
        if (group.categoryLabel !== lastCategory) {
            lines.push('', `## ${group.categoryLabel}`, '');
            lastCategory = group.categoryLabel;
        }

        if (group.namespaceLabel !== group.categoryLabel) {
            lines.push(`### ${group.namespaceLabel}`, '');
        }

        for (const entry of group.entries) {
            lines.push(`- [${entry.title}](./${entry.slug}.md) — ${entry.kindLabel}`);
        }
    }

    return `${lines.join('\n')}\n`;
}

function rewriteApiHref(href, currentSlug) {
    const localePrefix = `/${LOCALE}/api/`;

    if (href.startsWith(localePrefix)) {
        const { pathname, trailing } = splitHref(href.slice(localePrefix.length));
        const targetSlug = pathname.replace(/\/$/, '');

        if (!targetSlug) {
            return `./index.md${trailing}`;
        }

        const rel = posix.relative(posix.dirname(currentSlug), targetSlug);
        const prefixed = rel.startsWith('.') ? rel : `./${rel}`;

        return `${prefixed}.md${trailing}`;
    }

    return /^https?:\/\//.test(href) ? href : undefined;
}

// ---------- Examples ----------

async function emitExamples() {
    if (!existsSync(examplesSourceDir)) {
        return [];
    }

    const slugs = (await readdir(examplesSourceDir, { withFileTypes: true }))
        .filter(entry => entry.isFile() && extname(entry.name) === '.json')
        .map(entry => entry.name.replace(/\.json$/, ''));

    const items = (
        await Promise.all(
            slugs.map(async slug => {
                const meta = JSON.parse(await readFile(resolve(examplesSourceDir, `${slug}.json`), 'utf8'));

                if (meta?.surfaces === 'none') {
                    return undefined;
                }

                const codePath = resolve(examplesSourceDir, `${slug}.ts`);
                const code = existsSync(codePath) ? await readFile(codePath, 'utf8') : '';
                const title = meta?.title?.[LOCALE] ?? meta?.title?.['en-US'] ?? slug;
                const tags = Array.isArray(meta?.tags) ? meta.tags : [];
                const order = typeof meta?.order === 'number' ? meta.order : Number.POSITIVE_INFINITY;
                const surfaces = Array.isArray(meta?.surfaces) ? meta.surfaces : ['examples', 'playground'];
                const hasLivePage = surfaces.includes('examples');

                await writeMarkdown(
                    resolve(llmRoot, 'examples', `${slug}.md`),
                    renderExampleMarkdown({ slug, title, tags, code, hasLivePage }),
                );

                return { slug, title, tags, order };
            }),
        )
    ).filter(Boolean);

    items.sort((left, right) => left.order - right.order || left.slug.localeCompare(right.slug));
    await writeMarkdown(resolve(llmRoot, 'examples', 'index.md'), renderExamplesIndex(items));

    return items;
}

function renderExampleMarkdown({ slug, title, tags, code, hasLivePage }) {
    const sections = [`# ${title}`];

    if (tags.length > 0) {
        sections.push(`Tags: ${tags.map(tag => `\`${tag}\``).join(', ')}`);
    }

    sections.push(`Source: \`website/src/content/examples/${slug}.ts\``);

    if (hasLivePage) {
        sections.push(`Live page: \`/${LOCALE}/examples/${slug}/\``);
    }

    sections.push(code.trim() ? `\`\`\`ts\n${code.trim()}\n\`\`\`` : '_No code attached._');

    return `${sections.join('\n\n')}\n`;
}

function renderExamplesIndex(items) {
    const lines = [
        '# Examples',
        '',
        '> Each example demonstrates one SDK capability. The markdown file contains the original TypeScript source.',
        '',
    ];

    for (const item of items) {
        const tagSuffix = item.tags.length > 0 ? ` — tags: ${item.tags.join(', ')}` : '';
        lines.push(`- [${item.title}](./${item.slug}.md)${tagSuffix}`);
    }

    return `${lines.join('\n')}\n`;
}

// ---------- Root index ----------

function renderRootIndex(manual, api, examples) {
    return [
        '# Aholo Viewer — AI-Friendly Documentation',
        '',
        'This directory is the machine-readable corpus of the Aholo Viewer docs.',
        'It is regenerated on every `pnpm build` from the same sources that produce the public website.',
        '',
        '## Entry Points',
        '',
        `- [Manual](./manual/index.md) — ${manual.length} pages`,
        `- [API Reference](./api/index.md) — ${api.length} symbols`,
        `- [Examples](./examples/index.md) — ${examples.length} runnable demos`,
        '',
        '## Recommended Reading Order',
        '',
        '1. `manual/getting-started.md` — install and bootstrap a viewer in minutes.',
        '2. `manual/basic-concepts.md` — mental model for scene, camera, renderer.',
        '3. Browse `api/` and `examples/` on demand.',
        '',
        '## Directory Layout',
        '',
        '```',
        'llm/',
        '  index.md       # this file',
        '  manual/        # user manual (markdown)',
        '  api/           # API reference (converted from TypeDoc HTML)',
        '  examples/      # runnable examples with TypeScript source',
        '```',
        '',
    ].join('\n');
}

function renderReadme() {
    return [
        '# /llm — AI-friendly docs',
        '',
        'This folder is generated by `scripts/generate-llm-docs.mjs` as part of `pnpm build`.',
        '',
        'It mirrors the human-facing site under `/{locale}/manual`, `/{locale}/api`, `/{locale}/examples`',
        'but as plain English markdown, which is easier for automated coding agents to parse.',
        '',
        'Do not edit files here directly — they will be regenerated on every build.',
        '',
    ].join('\n');
}

function renderLlmsTxt(manual, api, examples) {
    return [
        '# Aholo Viewer',
        '',
        '> High-performance 3D Gaussian Splatting rendering for web applications.',
        '',
        'AI assistants should use the markdown corpus under `/llm/` before scraping the human-facing site.',
        '',
        '## Primary Docs',
        '',
        '- [AI documentation index](/llm/index.md): overview and recommended reading order.',
        `- [Manual](/llm/manual/index.md): product manual, ${manual.length} pages.`,
        `- [API Reference](/llm/api/index.md): exported SDK symbols, ${api.length} entries.`,
        `- [Examples](/llm/examples/index.md): runnable TypeScript examples, ${examples.length} demos.`,
        '',
        '## Recommended Use',
        '',
        '- Start with `/llm/manual/getting-started.md` for setup.',
        '- Read `/llm/manual/basic-concepts.md` for the scene, camera, and renderer model.',
        '- Use `/llm/api/index.md` to locate public exports.',
        '- Use `/llm/examples/index.md` for runnable integration patterns.',
        '',
    ].join('\n');
}

// ---------- Helpers ----------

async function writeMarkdown(filePath, content) {
    await mkdir(dirname(filePath), { recursive: true });
    await writeFile(filePath, content, 'utf8');
}

function nonEmptyString(value) {
    if (typeof value !== 'string') {
        return undefined;
    }

    const trimmed = value.trim();
    return trimmed === '' ? undefined : trimmed;
}

function finiteNumber(value) {
    const number = Number(value);
    return Number.isFinite(number) ? number : undefined;
}

function normalizeWhitespace(value) {
    return value.replace(/\s+/g, ' ').trim();
}

await runCli(() => generateLlmDocs());
