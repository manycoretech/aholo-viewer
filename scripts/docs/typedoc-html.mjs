import { posix } from 'node:path';
import { toKebabCase } from './api-namespaces.mjs';

export function cleanTypeDocHtml(rawHtml) {
    let html = rawHtml
        .replaceAll('\u00a0', ' ')
        .replace(/<svg\b[^>]*>\s*<use\s+href=(["'])[^"']*assets\/icons\.svg#[^"']+\1><\/use>\s*<\/svg>/g, '')
        .replace(/<code class="tsd-tag">Optional<\/code>/g, '');

    html = removeIndexGroups(html);
    html = inlineDefaultValues(html);
    html = removeRedundantTypeDeclarationSignatures(html);
    html = ensureGroupHeadingIds(html);

    return html;
}

export function extractApiHeadings(html) {
    const sectionHeadings = [
        ...html.matchAll(
            /<summary\b[^>]*\bdata-key=(["'])section-[^"']+\1[^>]*>\s*<h2\b[^>]*\bid=(["'])([^"']+)\2[^>]*>([\s\S]*?)<\/h2>/g,
        ),
    ].map(match => ({
        depth: 2,
        index: match.index ?? 0,
        slug: match[3],
        text: extractHeadingText(match[4]),
    }));

    const memberHeadings = [...html.matchAll(/<h3\b[^>]*\bid=(["'])([^"']+)\1[^>]*>([\s\S]*?)<\/h3>/g)].map(match => ({
        depth: 3,
        index: match.index ?? 0,
        slug: match[2],
        text: extractHeadingText(match[3]),
    }));

    return [...sectionHeadings, ...memberHeadings]
        .filter(heading => heading.text !== '')
        .sort((left, right) => left.index - right.index)
        .map(({ index: _index, ...heading }) => heading);
}

export function rewriteApiHtmlLinks(html, sourcePath, targetPaths, locale) {
    const sourceDir = posix.dirname(sourcePath);

    return html.replace(
        /\bhref=(["'])(?![a-z][a-z0-9+.-]*:|#|\/)([^"']+?\.html)(#[^"']*)?\1/gi,
        (match, quote, href, hash = '') => {
            const targetSourcePath = posix.normalize(sourceDir === '.' ? href : `${sourceDir}/${href}`);
            const targetSlug = targetPaths.get(targetSourcePath);

            if (!targetSlug) {
                return match;
            }

            return `href=${quote}/${locale}/api/${targetSlug}/${hash}${quote}`;
        },
    );
}

function removeIndexGroups(html) {
    return replaceElementBlocks(
        html,
        /<section\b[^>]*class=(["'])[^"']*\btsd-index-group\b[^"']*\1[^>]*>/g,
        'section',
        () => '',
    );
}

function inlineDefaultValues(html) {
    // Process nested parameter blocks before enclosing member blocks so parameter defaults stay on their parameter.
    const withParameters = replaceElementBlocks(
        html,
        /<li\b[^>]*class=(["'])[^"']*\btsd-parameter\b[^"']*\1[^>]*>/g,
        'li',
        inlineDefaultValueInBlock,
    );

    return replaceElementBlocks(
        withParameters,
        /<section\b[^>]*class=(["'])[^"']*\btsd-member\b[^"']*\1[^>]*>/g,
        'section',
        inlineDefaultValueInBlock,
    );
}

function inlineDefaultValueInBlock(block) {
    const defaultBlock = block.match(/<div class="tsd-tag-default(?:Value)?">[\s\S]*?<\/div>/)?.[0];

    if (!defaultBlock) {
        return block;
    }

    const defaultValue = extractDefaultValue(defaultBlock);

    if (!defaultValue) {
        return block;
    }

    const withoutDefault = block
        .replace(defaultBlock, '')
        .replace(/<div class="tsd-comment tsd-typography">\s*<\/div>/g, '');

    return appendDefaultValueToTitle(withoutDefault, defaultValue);
}

function extractDefaultValue(defaultBlock) {
    const content = defaultBlock
        .replace(/^<div class="tsd-tag-default(?:Value)?">/, '')
        .replace(/<\/div>$/, '')
        .replace(/<h4\b[\s\S]*?<\/h4>/, '')
        .trim();
    const paragraphs = [...content.matchAll(/<p>([\s\S]*?)<\/p>/g)].map(match => match[1].trim()).filter(Boolean);
    const primary = paragraphs[0] ?? content;
    const inlineCodeMatch = primary.match(/<code(?:\s[^>]*)?>([\s\S]*?)<\/code>/);

    if (inlineCodeMatch) {
        return inlineCodeMatch[1].trim();
    }

    return (paragraphs.length > 0 ? paragraphs.join(' ') : content).trim();
}

function appendDefaultValueToTitle(block, defaultValue) {
    const defaultHtml = `<code class="tsd-default-value">${defaultValue}</code>`;
    const withHeading = block.replace(/<(h3|h5)\b([^>]*)>([\s\S]*?)<\/\1>/, (_match, tagName, attrs, inner) => {
        const updatedInner = inner.replace(
            /(\s*<a\b[^>]*class=(["'])[^"']*\btsd-anchor-icon\b[^"']*\2[^>]*><\/a>\s*)$/,
            `${defaultHtml}$1`,
        );

        return updatedInner === inner
            ? `<${tagName}${attrs}>${inner}${defaultHtml}</${tagName}>`
            : `<${tagName}${attrs}>${updatedInner}</${tagName}>`;
    });

    if (withHeading !== block) {
        return withHeading;
    }

    return block.replace(/(<span\b[^>]*>[\s\S]*?)(<\/span>)/, `$1${defaultHtml}$2`);
}

function removeRedundantTypeDeclarationSignatures(html) {
    return replaceElementBlocks(
        html,
        /<section\b[^>]*class=(["'])[^"']*\btsd-member\b[^"']*\1[^>]*>/g,
        'section',
        block =>
            block.includes('<div class="tsd-type-declaration">')
                ? block
                      .replace(/<div class="tsd-signature\b[^>]*>[\s\S]*?<\/div>/, '')
                      .replace(/(<div class="tsd-type-declaration">)\s*<h4>Type Declaration<\/h4>/, '$1')
                : block,
    );
}

function ensureGroupHeadingIds(html) {
    const usedSlugs = new Map();

    return html.replace(
        /(<summary\b[^>]*\bdata-key=(["'])section-[^"']+\2[^>]*>\s*)<h2\b(?![^>]*\bid=)([^>]*)>([\s\S]*?)<\/h2>/g,
        (_match, summaryOpen, _quote, attrs, inner) => {
            const baseSlug = toKebabCase(extractHeadingText(inner)) || 'section';
            const count = usedSlugs.get(baseSlug) ?? 0;
            const slug = count === 0 ? baseSlug : `${baseSlug}-${count + 1}`;

            usedSlugs.set(baseSlug, count + 1);
            return `${summaryOpen}<h2${attrs} id="${slug}">${inner}</h2>`;
        },
    );
}

function replaceElementBlocks(content, startPattern, tagName, replacer) {
    let output = '';
    let cursor = 0;
    let match;

    while ((match = startPattern.exec(content))) {
        if (match.index < cursor) {
            continue;
        }

        const end = findMatchingElementEnd(content, match.index, tagName);

        if (end === -1) {
            continue;
        }

        output += content.slice(cursor, match.index);
        output += replacer(content.slice(match.index, end));
        cursor = end;
        startPattern.lastIndex = end;
    }

    return output + content.slice(cursor);
}

function findMatchingElementEnd(content, start, tagName) {
    const tagPattern = new RegExp(`</?${tagName}\\b[^>]*>`, 'g');
    tagPattern.lastIndex = start;

    let depth = 0;
    let match;

    while ((match = tagPattern.exec(content))) {
        depth += match[0].startsWith('</') ? -1 : 1;

        if (depth === 0) {
            return tagPattern.lastIndex;
        }
    }

    return -1;
}

function extractHeadingText(innerHtml) {
    return decodeBasicHtmlEntities(
        innerHtml
            .replace(/<a\b[^>]*class=(["'])[^"']*\btsd-anchor-icon\b[^"']*\1[^>]*><\/a>/g, '')
            .replace(/<code class="tsd-default-value">[\s\S]*?<\/code>/g, '')
            .replace(/<code class="tsd-tag">[\s\S]*?<\/code>/g, '')
            .replace(/<span class="tsd-flag">[\s\S]*?<\/span>/g, '')
            .replace(/<wbr\s*\/?>/g, '')
            .replace(/<[^>]*>/g, '')
            .trim(),
    );
}

function decodeBasicHtmlEntities(value) {
    return value
        .replaceAll('&lt;', '<')
        .replaceAll('&gt;', '>')
        .replaceAll('&quot;', '"')
        .replaceAll('&#39;', "'")
        .replaceAll('&amp;', '&');
}
