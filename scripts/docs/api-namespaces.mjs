import { readFile } from 'node:fs/promises';
import {
    SyntaxKind,
    canHaveModifiers,
    isExportDeclaration,
    isIdentifier,
    isModuleDeclaration,
    isNamedExports,
} from 'typescript/ast';
import { API } from 'typescript/sync';
import { formatWorkspacePath } from '../lib/workspace.mjs';

const PREFERRED_NAMESPACE_ORDER = [
    'core',
    'events',
    'animation',
    'splat-loader',
    'draco-loader',
    'gltf-loader',
    'splat-utils',
    'xr',
];

export async function discoverApiNamespaces(declarationPath) {
    let sourceText;

    try {
        sourceText = await readFile(declarationPath, 'utf8');
    } catch (error) {
        if (error?.code === 'ENOENT') {
            throw new Error(
                `Renderer declaration not found at ${formatWorkspacePath(declarationPath)}. Run pnpm build:renderer first.`,
            );
        }

        throw error;
    }

    const api = new API();

    try {
        const retained = api.createSourceFile(declarationPath, sourceText);

        try {
            const sourceFile = retained.sourceFile;
            const declaredNamespaces = collectDeclaredNamespaces(sourceFile);
            const namespaces = [createNamespaceEntry('Core')];
            const seenSlugs = new Set(['core']);

            for (const label of collectExportedNamespaceLabels(sourceFile, declaredNamespaces)) {
                const entry = createNamespaceEntry(label);

                if (seenSlugs.has(entry.slug)) {
                    continue;
                }

                seenSlugs.add(entry.slug);
                namespaces.push(entry);
            }

            return sortNamespaces(namespaces);
        } finally {
            retained.dispose();
        }
    } finally {
        api.close();
    }
}

export function toKebabCase(value) {
    return value
        .replace(/([A-Z]+)([A-Z][a-z])/g, '$1-$2')
        .replace(/([a-z])([A-Z])/g, '$1-$2')
        .replace(/([A-Za-z])(\d+)/g, '$1-$2')
        .replace(/[\s_]+/g, '-')
        .toLowerCase();
}

function createNamespaceEntry(label) {
    const slug = toKebabCase(label);

    return {
        slug,
        name: label,
        category: slug,
        categoryLabel: label,
        namespaceLabel: label,
    };
}

function collectDeclaredNamespaces(sourceFile) {
    const names = new Set();

    for (const statement of sourceFile.statements) {
        if (isModuleDeclaration(statement) && isIdentifier(statement.name)) {
            names.add(statement.name.text);
        }
    }

    return names;
}

function collectExportedNamespaceLabels(sourceFile, declaredNamespaces) {
    const labels = [];

    for (const statement of sourceFile.statements) {
        if (isModuleDeclaration(statement) && hasExportModifier(statement) && isIdentifier(statement.name)) {
            labels.push(statement.name.text);
            continue;
        }

        if (!isExportDeclaration(statement) || !statement.exportClause || !isNamedExports(statement.exportClause)) {
            continue;
        }

        for (const element of statement.exportClause.elements) {
            const localName = element.propertyName?.text ?? element.name.text;

            if (declaredNamespaces.has(localName)) {
                labels.push(element.name.text);
            }
        }
    }

    return labels;
}

function hasExportModifier(node) {
    return Boolean(
        canHaveModifiers(node) && node.getModifiers()?.some(modifier => modifier.kind === SyntaxKind.ExportKeyword),
    );
}

function sortNamespaces(namespaces) {
    const rankBySlug = new Map(PREFERRED_NAMESPACE_ORDER.map((slug, index) => [slug, index]));

    return namespaces
        .map((namespace, sourceIndex) => ({ namespace, sourceIndex }))
        .sort((left, right) => {
            const leftRank = rankBySlug.get(left.namespace.slug) ?? Number.POSITIVE_INFINITY;
            const rightRank = rankBySlug.get(right.namespace.slug) ?? Number.POSITIVE_INFINITY;

            return leftRank - rightRank || left.sourceIndex - right.sourceIndex;
        })
        .map(({ namespace }) => namespace);
}
