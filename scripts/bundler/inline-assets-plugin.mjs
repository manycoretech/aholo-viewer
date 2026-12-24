import { readFile } from 'node:fs/promises';
import { applyWorkerHostTransforms } from './worker-host-transforms.mjs';

const BLOB_RUNTIME_MODULE_ID = 'aholo-blob-runtime';
const BLOB_RUNTIME_SOURCE = `export function createInlineBlobUrlGetter(source) {
    let blobUrl;
    return () => {
        if (typeof Blob === "undefined" || typeof URL === "undefined" || typeof URL.createObjectURL !== "function") {
            throw new Error("Blob URLs are not supported in this environment.");
        }
        if (!blobUrl) {
            blobUrl = URL.createObjectURL(new Blob([source], { type: "text/javascript" }));
        }
        return blobUrl;
    };
}

export function createInlineWorkerFactory(source) {
    const getBlobUrl = createInlineBlobUrlGetter(source);
    return () => {
        if (typeof Worker === "undefined") {
            throw new Error("Web Workers are not supported in this environment.");
        }
        return new Worker(getBlobUrl(), { type: "module" });
    };
}
`;

const NODE_BUILTIN_SHIMS = {
    fs: `const errorMessage = "Node file loading is not available in the browser build.";
module.exports = {
    readFileSync() {
        throw new Error(errorMessage);
    },
    readFile(_filePath, options, callback) {
        const done = typeof options === "function" ? options : callback;
        if (typeof done === "function") {
            done(new Error(errorMessage));
        }
    },
};
`,
    path: `module.exports = {
    dirname() {
        return "";
    },
    normalize(value) {
        return value;
    },
};
`,
};

export function createInlineAssetsPlugin({ tsApi, workers, inlineTexts }) {
    return {
        name: 'aholo-inline-assets',
        setup(buildContext) {
            buildContext.onResolve({ filter: /^aholo-blob-runtime$/ }, () => ({
                path: BLOB_RUNTIME_MODULE_ID,
                namespace: BLOB_RUNTIME_MODULE_ID,
            }));

            buildContext.onLoad({ filter: /.*/, namespace: BLOB_RUNTIME_MODULE_ID }, () => ({
                contents: BLOB_RUNTIME_SOURCE,
                loader: 'js',
            }));

            registerPrefixedVirtualModule(buildContext, 'aholo-inline-text:', 'text', id => {
                const payload = inlineTexts.get(id);

                if (payload === undefined) {
                    throw new Error(`Missing inlined text payload for ${id}.`);
                }

                return payload;
            });

            registerPrefixedVirtualModule(
                buildContext,
                'aholo-inline-worker:',
                'js',
                id => `import { createInlineWorkerFactory } from ${JSON.stringify(BLOB_RUNTIME_MODULE_ID)};
import source from ${JSON.stringify(`aholo-inline-text:${id}`)};
export default createInlineWorkerFactory(source);
`,
            );

            registerPrefixedVirtualModule(
                buildContext,
                'aholo-inline-blob-url:',
                'js',
                id => `import { createInlineBlobUrlGetter } from ${JSON.stringify(BLOB_RUNTIME_MODULE_ID)};
import source from ${JSON.stringify(`aholo-inline-text:${id}`)};
export default createInlineBlobUrlGetter(source);
`,
            );

            for (const worker of workers) {
                buildContext.onLoad({ filter: worker.hostFilter }, async args => {
                    const source = await readFile(args.path, 'utf8');
                    const contents = applyWorkerHostTransforms(tsApi, args.path, source, worker.transforms);

                    return { contents, loader: 'ts' };
                });
            }
        },
    };
}

export function createNodeBuiltinsShimPlugin() {
    const namespace = 'aholo-node-shim';

    return {
        name: 'aholo-node-builtins-shim',
        setup(buildContext) {
            buildContext.onResolve({ filter: /^(?:node:)?(fs|path)$/ }, args => ({
                path: args.path.replace(/^node:/, ''),
                namespace,
            }));

            buildContext.onLoad({ filter: /.*/, namespace }, args => {
                const contents = NODE_BUILTIN_SHIMS[args.path];

                if (!contents) {
                    throw new Error(`Unsupported Node builtin shim: ${args.path}`);
                }

                return { contents, loader: 'js' };
            });
        },
    };
}

function registerPrefixedVirtualModule(buildContext, prefix, loader, resolveContents) {
    const namespace = prefix.slice(0, -1);
    const filter = new RegExp(`^${prefix.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')}`);

    buildContext.onResolve({ filter }, args => ({
        path: args.path.slice(prefix.length),
        namespace,
    }));

    buildContext.onLoad({ filter: /.*/, namespace }, args => ({
        contents: resolveContents(args.path),
        loader,
    }));
}
