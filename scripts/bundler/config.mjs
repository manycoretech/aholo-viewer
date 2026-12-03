import { resolve } from 'node:path';
import { workspaceRoot } from '../lib/workspace.mjs';
import {
    createLazySortWorkerInitTransform,
    createWorkerFactoryTransform,
    guardNavigatorConcurrencyTransform,
} from './worker-host-transforms.mjs';

export const EGS_PACKAGE_SCOPE = '@qunhe/';

export const SORT_WASM_ASSET = {
    id: 'sort-wasm',
    path: resolve(workspaceRoot, 'external/egs-core/packages/utils/splat-utils/sort-wasm/sort.js'),
};

export const RENDERER_WORKERS = [
    {
        id: 'splat-worker',
        entry: resolve(workspaceRoot, 'external/egs-core/packages/loaders/splat-loader/worker.ts'),
        entryLabel: 'splat worker entry',
        hostFilter: /loaders[\\/]splat-loader[\\/]index\.ts$/,
        transforms: [
            createWorkerFactoryTransform('splat-worker', 'splat worker entry'),
            guardNavigatorConcurrencyTransform,
        ],
    },
    {
        id: 'transcoder-worker',
        entry: resolve(
            workspaceRoot,
            'external/egs-core/packages/loaders/texture-loader/ktx2/basis/worker/transcoder.worker.ts',
        ),
        entryLabel: 'texture transcoder worker entry',
        hostFilter: /loaders[\\/]texture-loader[\\/]ktx2[\\/]basis[\\/]worker[\\/]pool\.ts$/,
        transforms: [createWorkerFactoryTransform('transcoder-worker', 'texture transcoder worker entry')],
    },
    {
        id: 'splat-sort-worker',
        entry: resolve(workspaceRoot, 'external/egs-core/packages/utils/splat-utils/worker.ts'),
        entryLabel: 'splat sort worker entry',
        hostFilter: /utils[\\/]splat-utils[\\/]sort\.ts$/,
        transforms: [
            createWorkerFactoryTransform('splat-sort-worker', 'splat sort worker entry'),
            createLazySortWorkerInitTransform(SORT_WASM_ASSET.id),
        ],
    },
];

export const RENDERER_INLINE_ASSETS = [SORT_WASM_ASSET];

export const RENDERER_COPIED_FILES = [
    {
        from: resolve(workspaceRoot, 'external/egs-core/packages/loaders/splat-loader/utils/zstd-wasm/LICENSE.zstd'),
        to: 'LICENSE.zstd',
    },
];
