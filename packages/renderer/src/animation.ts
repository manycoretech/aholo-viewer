import type { Material, SkinnedMesh, SourceTexture } from '@qunhe/egs';
import { AnimationPlugin as BaseAnimationPlugin, type AnimationMixer, type Skeleton } from '@qunhe/egs-animation';

export type AnimationPlugin = Omit<BaseAnimationPlugin, 'bindSkinned' | 'unbindSkinned'> & {
    bindSkinned<M extends Material = Material>(
        mesh: SkinnedMesh<M, SourceTexture>,
        skeleton: Skeleton,
        mixer: AnimationMixer,
    ): void;
    unbindSkinned<M extends Material = Material>(mesh: SkinnedMesh<M, SourceTexture>): void;
};

export const AnimationPlugin: {
    new (): AnimationPlugin;
    prototype: AnimationPlugin;
} = BaseAnimationPlugin;

export {
    SkeletonUpdatedEvent,
    AnimationMixer,
    AnimationAction,
    AnimationFinishEvent,
    Skeleton,
    type AnimationClip,
    type KeyframeTrack,
    Blend,
    Loop,
    InterpolationMode,
} from '@qunhe/egs-animation';
