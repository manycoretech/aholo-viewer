const VOID_TAGS = new Set([
    'area',
    'base',
    'br',
    'col',
    'embed',
    'hr',
    'img',
    'input',
    'link',
    'meta',
    'param',
    'source',
    'track',
    'wbr',
]);

const SKIPPED_TAGS = new Set(['svg', 'script', 'style']);
const BLOCK_CONTAINER_TAGS = new Set(['article', 'aside', 'details', 'div', 'p', 'section', 'summary']);

export function htmlToMarkdown(html, { rewriteLink } = {}) {
    const root = parseHtmlFragment(html);
    const rendered = renderChildren(root.children, { rewriteLink, listDepth: 0 });

    return rendered
        .replace(/[ \t]+\n/g, '\n')
        .replace(/\n{3,}/g, '\n\n')
        .trim();
}

function parseHtmlFragment(html) {
    const root = { type: 'root', children: [] };
    const stack = [root];
    const tokenPattern = /<!--[\s\S]*?-->|<\/([a-zA-Z][\w-]*)\s*>|<([a-zA-Z][\w-]*)([^>]*?)(\/?)>/g;

    let cursor = 0;
    let match;

    while ((match = tokenPattern.exec(html))) {
        if (match.index > cursor) {
            appendText(stack[stack.length - 1], html.slice(cursor, match.index));
        }

        cursor = tokenPattern.lastIndex;

        if (match[0].startsWith('<!--')) {
            continue;
        }

        const closingTag = match[1]?.toLowerCase();

        if (closingTag) {
            closeTag(stack, closingTag);
            continue;
        }

        const tag = match[2].toLowerCase();
        const attrs = parseAttributes(match[3]);
        const selfClosing = match[4] === '/' || VOID_TAGS.has(tag);
        const element = { type: 'element', tag, attrs, children: [] };

        stack[stack.length - 1].children.push(element);

        if (!selfClosing) {
            stack.push(element);
        }
    }

    if (cursor < html.length) {
        appendText(stack[stack.length - 1], html.slice(cursor));
    }

    return root;
}

function appendText(parent, rawText) {
    if (!rawText) {
        return;
    }

    parent.children.push({ type: 'text', value: decodeHtmlEntities(rawText) });
}

function closeTag(stack, tag) {
    for (let index = stack.length - 1; index > 0; index -= 1) {
        if (stack[index].tag === tag) {
            stack.length = index;
            return;
        }
    }
}

function parseAttributes(rawAttrs) {
    const attrs = {};
    const attrPattern = /([a-zA-Z_:][\w:.-]*)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s"'=<>`]+)))?/g;
    let match;

    while ((match = attrPattern.exec(rawAttrs))) {
        const name = match[1].toLowerCase();
        const value = match[2] ?? match[3] ?? match[4] ?? '';

        attrs[name] = decodeHtmlEntities(value);
    }

    return attrs;
}

function renderChildren(nodes, ctx) {
    return nodes.map(node => renderNode(node, ctx)).join('');
}

function renderNode(node, ctx) {
    if (node.type === 'text') {
        return node.value;
    }

    const { tag, attrs, children } = node;
    const classes = getClassSet(attrs.class);

    if (SKIPPED_TAGS.has(tag) || tag === 'wbr') {
        return '';
    }

    if (tag === 'a' && classes.has('tsd-anchor-icon')) {
        return '';
    }

    if (tag === 'br') {
        return '\n';
    }

    if (tag === 'hr') {
        return '\n\n---\n\n';
    }

    if (tag === 'pre') {
        return renderPre(node);
    }

    if (tag === 'code') {
        return renderInlineCode(node, classes);
    }

    if (/^h[1-6]$/.test(tag)) {
        const level = Number(tag[1]);
        const text = normalizeInline(renderHeadingChildren(children, ctx));

        return text ? `\n\n${'#'.repeat(level)} ${text}\n\n` : '';
    }

    if (tag === 'a') {
        return renderLink(attrs, children, ctx);
    }

    if (tag === 'strong' || tag === 'b') {
        const text = normalizeInline(renderChildren(children, ctx));
        return text ? `**${text}**` : '';
    }

    if (tag === 'em' || tag === 'i') {
        const text = normalizeInline(renderChildren(children, ctx));
        return text ? `*${text}*` : '';
    }

    if (tag === 'blockquote') {
        const inner = renderChildren(children, ctx).trim();
        if (!inner) {
            return '';
        }
        const quoted = inner
            .split('\n')
            .map(line => (line.trim() ? `> ${line}` : '>'))
            .join('\n');
        return `\n\n${quoted}\n\n`;
    }

    if (tag === 'ul' || tag === 'ol') {
        if (classes.has('tsd-signatures') || classes.has('tsd-parameters')) {
            return renderBlockList(children, ctx);
        }

        return renderList(tag === 'ol', children, ctx);
    }

    if (tag === 'table') {
        return renderTable(node, ctx);
    }

    if (tag === 'div' && classes.has('tsd-signature')) {
        const signature = normalizeInline(renderChildren(children, ctx));
        return signature ? `\n\n${signature}\n\n` : '';
    }

    if (BLOCK_CONTAINER_TAGS.has(tag)) {
        const inner = renderChildren(children, ctx).trim();
        return inner ? `\n\n${inner}\n\n` : '';
    }

    return renderChildren(children, ctx);
}

function renderHeadingChildren(children, ctx) {
    const parts = [];

    for (const child of children) {
        if (child.type === 'element' && child.tag === 'code') {
            const classes = getClassSet(child.attrs.class);
            const codeText = normalizeInline(extractPlainText(child));

            if (!codeText) {
                continue;
            }

            if (classes.has('tsd-tag')) {
                parts.push(`\`${codeText}\` `);
                continue;
            }

            if (classes.has('tsd-default-value')) {
                parts.push(` = \`${codeText}\``);
                continue;
            }
        }

        parts.push(renderNode(child, ctx));
    }

    return parts.join('');
}

function renderPre(node) {
    const codeChild = node.children.find(child => child.type === 'element' && child.tag === 'code');
    const langClass = codeChild?.attrs.class ?? '';
    const lang = langClass.match(/language-([\w-]+)/)?.[1] ?? '';
    const text = extractPlainText(codeChild ?? node)
        .replace(/^\n+/, '')
        .replace(/\n+$/, '');

    return `\n\n\`\`\`${lang}\n${text}\n\`\`\`\n\n`;
}

function renderInlineCode(node, classes) {
    const text = normalizeInline(extractPlainText(node)).replaceAll('`', '\\`');

    if (!text) {
        return '';
    }

    if (classes.has('tsd-default-value')) {
        return ` = \`${text}\``;
    }

    return `\`${text}\``;
}

function renderLink(attrs, children, ctx) {
    const text = normalizeInline(renderChildren(children, ctx));
    const rawHref = (attrs.href ?? '').trim();

    if (!rawHref) {
        return text;
    }

    const finalHref = ctx.rewriteLink ? (ctx.rewriteLink(rawHref) ?? rawHref) : rawHref;

    if (!text) {
        return finalHref;
    }

    return `[${text}](${finalHref})`;
}

function renderBlockList(children, ctx) {
    const blocks = [];

    for (const child of children) {
        if (child.type !== 'element' || child.tag !== 'li') {
            continue;
        }

        const rendered = renderChildren(child.children, ctx).trim();

        if (rendered) {
            blocks.push(rendered);
        }
    }

    return blocks.length > 0 ? `\n\n${blocks.join('\n\n')}\n\n` : '';
}

function renderList(ordered, children, ctx) {
    const lines = [];
    const indent = '  '.repeat(ctx.listDepth);
    let index = 1;

    for (const child of children) {
        if (child.type !== 'element' || child.tag !== 'li') {
            continue;
        }

        const nestedLists = [];
        const bodyNodes = [];

        for (const itemChild of child.children) {
            if (itemChild.type === 'element' && (itemChild.tag === 'ul' || itemChild.tag === 'ol')) {
                nestedLists.push(itemChild);
            } else {
                bodyNodes.push(itemChild);
            }
        }

        const itemText = renderListItemBody(bodyNodes, ctx);
        const bullet = ordered ? `${index}.` : '-';

        if (itemText) {
            const [firstLine, ...restLines] = itemText.split('\n');
            lines.push(`${indent}${bullet} ${firstLine}`);

            for (const extraLine of restLines) {
                lines.push(extraLine ? `${indent}  ${extraLine}` : '');
            }

            index += 1;
        }

        for (const nested of nestedLists) {
            const nestedText = renderNode(nested, { ...ctx, listDepth: ctx.listDepth + 1 }).trimEnd();

            if (nestedText) {
                lines.push(nestedText.replace(/^\n+/, ''));
            }
        }
    }

    if (lines.length === 0) {
        return '';
    }

    return ctx.listDepth === 0 ? `\n\n${lines.join('\n')}\n\n` : `\n${lines.join('\n')}`;
}

function renderListItemBody(nodes, ctx) {
    const rendered = renderChildren(nodes, ctx)
        .replace(/[ \t]+\n/g, '\n')
        .replace(/\n{3,}/g, '\n\n')
        .trim();

    if (!rendered.includes('\n')) {
        return normalizeInline(rendered);
    }

    return rendered
        .split('\n\n')
        .map(paragraph => normalizeInline(paragraph))
        .filter(Boolean)
        .join('\n');
}

function renderTable(tableNode, ctx) {
    const rows = [];
    collectElements(tableNode, 'tr', rows);

    if (rows.length === 0) {
        return '';
    }

    const matrix = rows
        .map(row =>
            row.children
                .filter(cell => cell.type === 'element' && (cell.tag === 'th' || cell.tag === 'td'))
                .map(cell => normalizeInline(renderChildren(cell.children, ctx)).replaceAll('|', '\\|')),
        )
        .filter(cells => cells.length > 0);

    if (matrix.length === 0) {
        return '';
    }

    const columnCount = Math.max(...matrix.map(row => row.length));
    const padRow = row => [...row, ...Array(columnCount - row.length).fill('')];
    const [header, ...body] = matrix.map(padRow);
    const lines = [
        `| ${header.join(' | ')} |`,
        `| ${header.map(() => '---').join(' | ')} |`,
        ...body.map(row => `| ${row.join(' | ')} |`),
    ];

    return `\n\n${lines.join('\n')}\n\n`;
}

function collectElements(node, tag, result) {
    if (node.type !== 'element') {
        return;
    }

    if (node.tag === tag) {
        result.push(node);
        return;
    }

    for (const child of node.children) {
        collectElements(child, tag, result);
    }
}

function extractPlainText(node) {
    if (node.type === 'text') {
        return node.value;
    }

    if (node.type === 'element' && (SKIPPED_TAGS.has(node.tag) || node.tag === 'wbr')) {
        return '';
    }

    return node.children.map(extractPlainText).join('');
}

function getClassSet(classAttr) {
    return new Set((classAttr ?? '').split(/\s+/).filter(Boolean));
}

function normalizeInline(value) {
    return value.replace(/\s+/g, ' ').trim();
}

function decodeHtmlEntities(value) {
    return value
        .replaceAll('&lt;', '<')
        .replaceAll('&gt;', '>')
        .replaceAll('&quot;', '"')
        .replaceAll('&#39;', "'")
        .replaceAll('&apos;', "'")
        .replaceAll('&nbsp;', ' ')
        .replace(/&#(\d+);/g, (_match, code) => String.fromCodePoint(Number(code)))
        .replace(/&#x([0-9a-fA-F]+);/g, (_match, code) => String.fromCodePoint(parseInt(code, 16)))
        .replaceAll('&amp;', '&');
}
