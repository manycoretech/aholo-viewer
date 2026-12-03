export function parseFrontmatter(source) {
    const openMatch = source.match(/^---[ \t]*\r?\n/);

    if (!openMatch) {
        return { frontmatter: {}, body: source, unterminated: false };
    }

    const rest = source.slice(openMatch[0].length);
    const closeMatch = rest.match(/\r?\n---[ \t]*(?:\r?\n|$)/);

    if (!closeMatch || closeMatch.index === undefined) {
        return { frontmatter: {}, body: source, unterminated: true };
    }

    const rawFrontmatter = rest.slice(0, closeMatch.index);
    const body = rest.slice(closeMatch.index + closeMatch[0].length);
    const frontmatter = {};

    for (const line of rawFrontmatter.split(/\r?\n/)) {
        const match = line.match(/^([A-Za-z0-9_-]+):\s*(.*)$/);

        if (!match) {
            continue;
        }

        frontmatter[match[1]] = stripMatchingQuotes(match[2].trim());
    }

    return { frontmatter, body, unterminated: false };
}

export function stripCodeFromMarkdown(markdown) {
    const lines = markdown.split(/\r?\n/);
    const keptLines = [];
    let fenceChar = '';
    let fenceLength = 0;

    for (const line of lines) {
        const fenceMatch = line.match(/^[ \t]{0,3}(`{3,}|~{3,})/);

        if (fenceChar) {
            if (fenceMatch && fenceMatch[1][0] === fenceChar && fenceMatch[1].length >= fenceLength) {
                const trailing = line.slice(fenceMatch[0].length).trim();

                if (trailing === '') {
                    fenceChar = '';
                    fenceLength = 0;
                }
            }
            continue;
        }

        if (fenceMatch) {
            fenceChar = fenceMatch[1][0];
            fenceLength = fenceMatch[1].length;
            continue;
        }

        keptLines.push(line.replace(/(`+)[^`]*?\1/g, ''));
    }

    return keptLines.join('\n');
}

export function parseMarkdownTarget(rawTarget) {
    const trimmed = rawTarget.trim();

    if (!trimmed) {
        return undefined;
    }

    if (trimmed.startsWith('<')) {
        const closingIndex = trimmed.indexOf('>');

        if (closingIndex > 1) {
            return {
                href: trimmed.slice(1, closingIndex).trim(),
                suffix: trimmed.slice(closingIndex + 1),
            };
        }
    }

    const match = trimmed.match(/^(\S+)(.*)$/s);

    return match ? { href: match[1], suffix: match[2] } : undefined;
}

export function splitHref(href) {
    const match = href.match(/^([^?#]*)([?#].*)?$/s);

    return {
        pathname: match?.[1] ?? href,
        trailing: match?.[2] ?? '',
    };
}

export function isExternalHref(href) {
    return /^[a-z][a-z\d+.-]*:/i.test(href);
}

export function isLocalHref(href) {
    return !href.startsWith('/') && !href.startsWith('#') && !isExternalHref(href);
}

export function createApiSymbolIndex(manifest) {
    const index = new Map();

    for (const entry of manifest?.entries ?? []) {
        addSymbol(index, entry.title, entry);
        addSymbol(index, `${entry.namespace}.${entry.title}`, entry);
    }

    return index;
}

export function resolveApiSymbol(symbolIndex, rawSymbol) {
    let symbol;

    try {
        symbol = decodeURIComponent(rawSymbol).trim();
    } catch {
        symbol = rawSymbol.trim();
    }

    if (!symbol) {
        return { status: 'empty', symbol: '' };
    }

    const matches = symbolIndex.get(symbol) ?? [];

    if (matches.length === 0) {
        return { status: 'missing', symbol };
    }

    if (matches.length > 1) {
        return { status: 'ambiguous', symbol, entries: matches };
    }

    return { status: 'ok', symbol, entry: matches[0] };
}

function addSymbol(index, symbol, entry) {
    const entries = index.get(symbol);

    if (entries) {
        entries.push(entry);
        return;
    }

    index.set(symbol, [entry]);
}

function stripMatchingQuotes(value) {
    if (
        value.length >= 2 &&
        ((value.startsWith('"') && value.endsWith('"')) || (value.startsWith("'") && value.endsWith("'")))
    ) {
        return value.slice(1, -1);
    }

    return value;
}
