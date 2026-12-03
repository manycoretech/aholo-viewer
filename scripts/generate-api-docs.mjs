import { mkdir, readdir, rm } from 'node:fs/promises';
import { extname, join, relative, resolve } from 'node:path';
import {
    Application,
    BaseRouter,
    DefaultTheme,
    JSX,
    PageEvent,
    PageKind,
    ReflectionKind,
    RendererEvent,
} from 'typedoc';
import { discoverApiNamespaces, toKebabCase } from './docs/api-namespaces.mjs';
import { cleanTypeDocHtml, extractApiHeadings, rewriteApiHtmlLinks } from './docs/typedoc-html.mjs';
import { runCli } from './lib/process.mjs';
import { readWebsiteLocales, toPosixPath, workspaceRoot, writeFileIfChanged } from './lib/workspace.mjs';

const rendererDeclaration = resolve(workspaceRoot, 'packages/renderer/dist/index.d.ts');
const tempOutputDir = resolve(workspaceRoot, 'node_modules/.cache/aholo-api-docs');
const contentRoot = resolve(workspaceRoot, 'website/.generated/api');

const API_KIND_BY_REFLECTION_KIND = new Map([
    [ReflectionKind.Class, 'class'],
    [ReflectionKind.Enum, 'enumeration'],
    [ReflectionKind.Function, 'function'],
    [ReflectionKind.Interface, 'interface'],
    [ReflectionKind.TypeAlias, 'type'],
    [ReflectionKind.Variable, 'variable'],
]);

const FOLDER_BY_KIND = {
    class: 'classes',
    enumeration: 'enumerations',
    function: 'functions',
    interface: 'interfaces',
    type: 'type-aliases',
    variable: 'variables',
};

const LABEL_BY_KIND = {
    class: 'Class',
    enumeration: 'Enumeration',
    function: 'Function',
    interface: 'Interface',
    type: 'Type Alias',
    variable: 'Variable',
};

async function generateApiDocs() {
    const locales = readWebsiteLocales();
    const apiNamespaces = await discoverApiNamespaces(rendererDeclaration);
    const namespaceBySlug = new Map(apiNamespaces.map(namespace => [namespace.slug, namespace]));
    const renderedPages = new Map();
    const pageOrder = new Map();

    await rm(tempOutputDir, { recursive: true, force: true });
    await mkdir(tempOutputDir, { recursive: true });
    await mkdir(contentRoot, { recursive: true });

    try {
        await runTypeDoc({ apiNamespaces, namespaceBySlug, renderedPages, pageOrder });
    } finally {
        await rm(tempOutputDir, { recursive: true, force: true });
    }

    const entries = [...renderedPages.values()]
        .sort((left, right) => left.sourceOrder - right.sourceOrder || left.title.localeCompare(right.title))
        .map((entry, index) => ({ ...entry, order: index + 1 }));

    const targetSlugs = new Map(entries.map(entry => [entry.sourcePath, entry.slug]));
    const expectedHtmlPaths = new Set();

    await writeManifests(apiNamespaces, entries);

    const writeTasks = [];

    for (const entry of entries) {
        for (const locale of locales) {
            const outputPath = resolve(contentRoot, locale, `${entry.slug}.html`);
            const content = `${rewriteApiHtmlLinks(entry.html, entry.sourcePath, targetSlugs, locale).trim()}\n`;

            expectedHtmlPaths.add(outputPath);
            writeTasks.push(writeFileIfChanged(outputPath, content));
        }
    }

    await Promise.all(writeTasks);
    await removeStaleHtmlFiles(contentRoot, expectedHtmlPaths);
    await pruneEmptyDirectories(contentRoot);

    console.log(`[api-docs] Generated ${entries.length} API HTML pages for ${locales.join(', ')}.`);
}

async function runTypeDoc({ namespaceBySlug, renderedPages, pageOrder }) {
    class AholoApiRouter extends BaseRouter {
        getPageKind(target) {
            if (target?.kindOf?.(ReflectionKind.SomeModule)) {
                return PageKind.Reflection;
            }

            return getApiKind(target) ? PageKind.Reflection : undefined;
        }

        getIdealBaseName(reflection) {
            const apiKind = getApiKind(reflection);
            const namespace = getReflectionNamespace(reflection, namespaceBySlug);

            if (!apiKind || !namespace) {
                return toKebabCase(reflection.name);
            }

            return [namespace.slug, FOLDER_BY_KIND[apiKind], toKebabCase(reflection.name)].join('/');
        }
    }

    class AholoApiFragmentTheme extends DefaultTheme {
        render(page) {
            if (!page.isReflectionEvent()) {
                return '';
            }

            const templates = {
                [PageKind.Reflection]: this.reflectionTemplate,
                [PageKind.Document]: this.documentTemplate,
                [PageKind.Index]: this.indexTemplate,
                [PageKind.Hierarchy]: this.hierarchyTemplate,
            };
            const template = templates[page.pageKind];

            return template ? JSX.renderElement(template(page)) : '';
        }
    }

    const app = await Application.bootstrapWithPlugins({
        entryPoints: [toPosixPath(rendererDeclaration)],
        out: toPosixPath(tempOutputDir),
        readme: 'none',
        router: 'aholo-api',
        theme: 'aholo-api-fragment',
        disableSources: true,
        excludeInternal: true,
        excludePrivate: true,
        excludeProtected: true,
        skipErrorChecking: true,
        sort: ['source-order'],
        validation: false,
        hideGenerator: true,
        includeHierarchySummary: false,
    });

    app.renderer.defineRouter('aholo-api', AholoApiRouter);
    app.renderer.defineTheme('aholo-api-fragment', AholoApiFragmentTheme);

    app.renderer.on(RendererEvent.BEGIN, event => {
        event.pages.forEach((page, index) => {
            pageOrder.set(toPosixPath(page.url), index + 1);
        });
    });

    app.renderer.on(PageEvent.END, event => {
        const sourcePath = toPosixPath(relative(tempOutputDir, event.filename));
        const metadata = createPageMetadata(event, sourcePath, namespaceBySlug, pageOrder);

        if (metadata) {
            renderedPages.set(sourcePath, metadata);
        }
    });

    const project = await app.convert();

    if (!project) {
        throw new Error('TypeDoc failed to convert the renderer declaration.');
    }

    await app.generateOutputs(project);
}

function createPageMetadata(event, sourcePath, namespaceBySlug, pageOrder) {
    const reflection = event.model;
    const kind = getApiKind(reflection);
    const namespace = getReflectionNamespace(reflection, namespaceBySlug);

    if (!kind || !namespace || !sourcePath.endsWith('.html')) {
        return undefined;
    }

    const html = cleanTypeDocHtml(event.contents ?? '');
    const title = reflection.name;

    return {
        sourcePath,
        slug: sourcePath.replace(/\.html$/, ''),
        title,
        description:
            getReflectionDescription(reflection) || `${namespace.name}.${title} exported from @manycore/aholo-viewer.`,
        sourceOrder: pageOrder.get(sourcePath) ?? Number.POSITIVE_INFINITY,
        kind,
        kindLabel: LABEL_BY_KIND[kind],
        namespace: namespace.name,
        namespaceLabel: namespace.namespaceLabel,
        category: namespace.category,
        categoryLabel: namespace.categoryLabel,
        signature: getReflectionSignature(reflection, kind),
        headings: getPageHeadings(html, event),
        html,
    };
}

async function writeManifests(apiNamespaces, entries) {
    const categories = [];
    const categoriesBySlug = new Map();
    const namespaces = [];

    for (const namespace of apiNamespaces) {
        let category = categoriesBySlug.get(namespace.category);

        if (!category) {
            category = {
                category: namespace.category,
                label: namespace.categoryLabel,
                namespaces: [],
            };
            categoriesBySlug.set(namespace.category, category);
            categories.push(category);
        }

        const namespaceEntry = {
            namespace: namespace.name,
            label: namespace.namespaceLabel,
            category: namespace.category,
            slug: namespace.slug,
        };

        namespaces.push(namespaceEntry);
        category.namespaces.push(namespaceEntry);
    }

    const manifest = {
        categories,
        namespaces,
        kinds: [...new Set(entries.map(entry => entry.kind))].sort(),
        entries: entries.map(({ html: _html, sourcePath: _sourcePath, sourceOrder: _sourceOrder, ...entry }) => entry),
    };
    const serialized = JSON.stringify(manifest, null, 2);
    const tsContent = [
        `export const apiManifest = ${serialized} as const;\n\n`,
        'export type ApiCategory = (typeof apiManifest.categories)[number]["category"];\n',
        'export type ApiNamespace = (typeof apiManifest.namespaces)[number]["namespace"];\n',
        'export type ApiKind = (typeof apiManifest.kinds)[number];\n',
        'export type ApiManifestEntry = (typeof apiManifest.entries)[number];\n',
        'export type ApiHeading = ApiManifestEntry["headings"][number];\n',
    ].join('');

    await Promise.all([
        writeFileIfChanged(resolve(contentRoot, 'manifest.json'), `${serialized}\n`),
        writeFileIfChanged(resolve(contentRoot, 'manifest.ts'), tsContent),
    ]);
}

function getApiKind(reflection) {
    for (const [reflectionKind, apiKind] of API_KIND_BY_REFLECTION_KIND) {
        if (reflection?.kindOf?.(reflectionKind)) {
            return apiKind;
        }
    }

    return undefined;
}

function getReflectionNamespace(reflection, namespaceBySlug) {
    let topLevel = reflection;

    while (topLevel?.parent && !topLevel.parent.isProject?.()) {
        topLevel = topLevel.parent;
    }

    return namespaceBySlug.get(toKebabCase(topLevel?.name ?? '')) ?? namespaceBySlug.get('core');
}

function getReflectionDescription(reflection) {
    return (
        displayPartsToText(reflection.comment?.summary) ||
        displayPartsToText(getPrimarySignature(reflection)?.comment?.summary) ||
        undefined
    );
}

function getReflectionSignature(reflection, kind) {
    const signature = kind === 'class' ? getConstructorSignature(reflection) : getPrimarySignature(reflection);

    if (signature) {
        const params = (signature.parameters ?? [])
            .map(param => {
                const optional = param.flags?.isOptional ? '?' : '';
                const type = param.type ? `: ${param.type.toString()}` : '';
                return `${param.name}${optional}${type}`;
            })
            .join(', ');
        const returnType = signature.type ? `: ${signature.type.toString()}` : '';
        const name = kind === 'class' ? `new ${reflection.name}` : reflection.name;

        return `${name}(${params})${returnType}`;
    }

    switch (kind) {
        case 'class':
            return `class ${reflection.name}`;
        case 'enumeration':
            return `enum ${reflection.name}`;
        case 'interface':
            return `interface ${reflection.name}`;
        case 'type':
            return `type ${reflection.name}${reflection.type ? ` = ${reflection.type.toString()}` : ''}`;
        case 'variable':
            return `const ${reflection.name}${reflection.type ? `: ${reflection.type.toString()}` : ''}`;
        default:
            return `${kind} ${reflection.name}`;
    }
}

function getConstructorSignature(reflection) {
    return reflection.children?.find(child => child.kindOf(ReflectionKind.Constructor))?.signatures?.[0];
}

function getPrimarySignature(reflection) {
    return reflection.signatures?.[0] ?? reflection.getSignature ?? reflection.setSignature;
}

function displayPartsToText(parts) {
    const text = parts
        ?.map(part => part.text)
        .join('')
        .replace(/\s+/g, ' ')
        .trim();

    return text || undefined;
}

function getPageHeadings(html, event) {
    const extracted = extractApiHeadings(html);

    if (extracted.length > 0) {
        return extracted;
    }

    return (event.pageHeadings ?? [])
        .map(heading => {
            const slug = heading.link?.replace(/^#/, '');
            return slug ? { depth: heading.level ?? 2, slug, text: heading.text } : undefined;
        })
        .filter(Boolean);
}

async function removeStaleHtmlFiles(directory, expectedPaths) {
    for (const entry of await readdir(directory, { withFileTypes: true })) {
        const entryPath = join(directory, entry.name);

        if (entry.isDirectory()) {
            await removeStaleHtmlFiles(entryPath, expectedPaths);
            continue;
        }

        if (entry.isFile() && extname(entry.name) === '.html' && !expectedPaths.has(resolve(entryPath))) {
            await rm(entryPath, { force: true });
        }
    }
}

async function pruneEmptyDirectories(directory) {
    for (const entry of await readdir(directory, { withFileTypes: true })) {
        if (entry.isDirectory()) {
            await pruneEmptyDirectories(join(directory, entry.name));
        }
    }

    if (resolve(directory) === resolve(contentRoot)) {
        return;
    }

    if ((await readdir(directory)).length === 0) {
        await rm(directory, { recursive: true, force: true });
    }
}

await runCli(() => generateApiDocs());
