import type { SourceTexture } from '@qunhe/egs';
import { loadGLTF as originLoadGLTF, type ParseResult as BaseParseResult } from '@qunhe/egs-gltf-loader';

export interface LoaderConfig {
    textureLoader: (url: string) => Promise<SourceTexture>;
}

export type ParseResult = BaseParseResult<SourceTexture>;

export function loadGLTF(data: ArrayBuffer | string, config: LoaderConfig): Promise<ParseResult> {
    return originLoadGLTF<SourceTexture>(data, config);
}
