export {
    type Viewer,
    type Viewport,
    type IViewerContext,
    createViewerContext,
    Object3D,
    Scene3D,
    Camera as Camera3D,
    PerspectiveCamera,
    OrthographicCamera,
    type Light,
    AmbientLight,
    DirectionalLight,
    BufferAttribute,
    InstancedBufferAttribute,
    BufferGeometry,
    FatLineBufferGeometry,
    type Material,
    PointsMaterial,
    LineBasicMaterial as LineMaterial,
    FatLineMaterial,
    Splat,
    SplatModifier,
    Mesh,
    Points,
    Line,
    LineSegments,
    FatLineSegments,
    InstanceMesh,
    WebGLDrawMode as DrawMode,
    WebGLTextureWrap as SamplerWrap,
    WebGLTextureFilter as SamplerFilter,
    Side,
    DepthModes,
    Blending,
    WebGLBlendingEquation as BlendingEquation,
    WebGLBlendingDst as BlendingFactor,
    WebGLStencilOp as StencilOp,
    WebGLStencilFunc as StencilFunc,
    Layers,
    type Intersection,
    Raycaster,
    DrawableRenderMode,
    ToneMapping,
    FilterTarget,
    SplatState,
    BackgroundMode,
    SourceTexture,
    TextureDimension,
    TextureViewDimension,
    TextureFormat,

    // Math
    Box3,
    Color,
    type ReadonlyColor,
    Euler,
    Frustum,
    Matrix3,
    type ReadonlyMatrix3,
    Matrix4,
    type ReadonlyMatrix4,
    Plane,
    Quaternion,
    Ray,
    Sphere,
    Vector2,
    type ReadonlyVector2,
    Vector3,
    type ReadonlyVector3,
    Vector4,
    type ReadonlyVector4,
} from '@qunhe/egs';

export { IntersectContainment, BVH, type BVHNode, type BVHSource } from '@qunhe/egs-lib';
export { downloadTexture, type LoaderOptions } from '@qunhe/egs-texture-loader';

import * as Events from './events.js';
import * as Animation from './animation.js';
import * as SplatLoader from './splat-loader.js';
import * as DracoLoader from './draco-loader.js';
import * as GLTFLoader from './gltf-loader.js';
import * as SplatUtils from './splat-utils.js';
export * as XR from './xr.js';

import {
    Application,
    BackgroundMode,
    type EngineInitializeConfig,
    Viewer,
    type Viewport,
    ToneMapping,
    Vector3,
    Color,
    Vector4,
    setViewerConfig as originSetViewerConfig,
    MeshBasicMaterial as BaseMeshBasicMaterial,
    MeshPhongMaterial as BaseMeshPhongMaterial,
    SpriteMaterial as BaseSpriteMaterial,
    Sprite as BaseSprite,
    PointLight as BasePointLight,
    SpotLight as BaseSpotLight,
    TypeAssert as BaseTypeAssert,
    type AmbientLight,
    type BufferAttribute,
    type BufferGeometry,
    type Camera as Camera3D,
    type DirectionalLight,
    type FatLineBufferGeometry,
    type FatLineSegments,
    type InstancedBufferAttribute,
    type InstanceMesh,
    type Light,
    type Line,
    type LineSegments,
    type Material,
    type Mesh,
    type Object3D,
    type OrthographicCamera,
    type PerspectiveCamera,
    type Points,
    type SourceTexture,
    type Splat,
    __INTERNAL__,
} from '@qunhe/egs';

import InstancedBufferGeometry = __INTERNAL__.InstancedBufferGeometry;
import CompressedSplat = __INTERNAL__.CompressedSplat;
import SuperCompressedSplat = __INTERNAL__.SuperCompressedSplat;
import SogSplat = __INTERNAL__.SogSplat;

export type MeshBasicMaterial = BaseMeshBasicMaterial<SourceTexture>;
export const MeshBasicMaterial: typeof BaseMeshBasicMaterial<SourceTexture> = BaseMeshBasicMaterial;
export type MeshPhongMaterial = BaseMeshPhongMaterial<SourceTexture>;
export const MeshPhongMaterial: typeof BaseMeshPhongMaterial<SourceTexture> = BaseMeshPhongMaterial;
export type SpriteMaterial = BaseSpriteMaterial<SourceTexture>;
export const SpriteMaterial: typeof BaseSpriteMaterial<SourceTexture> = BaseSpriteMaterial;
export type Sprite = BaseSprite<SourceTexture>;
export const Sprite: typeof BaseSprite<SourceTexture> = BaseSprite;
export type PointLight = BasePointLight<SourceTexture>;
export const PointLight: typeof BasePointLight<SourceTexture> = BasePointLight;
export type SpotLight = BaseSpotLight<SourceTexture>;
export const SpotLight: typeof BaseSpotLight<SourceTexture> = BaseSpotLight;

export const TypeAssert: {
    isObject3D(o: any): o is Object3D;
    isMaterial(m: any): m is Material;
    isBufferGeometry(geometry: any): geometry is BufferGeometry;
    isInstancedBufferGeometry(geometry: any): geometry is InstancedBufferGeometry;
    isFatlineBufferGeometry(geometry: any): geometry is FatLineBufferGeometry;
    isMesh(obj: any): obj is Mesh;
    isLineLike(obj: any): obj is Line | LineSegments | FatLineSegments;
    isFatLineSegmentsDecideByUser(object: any): object is FatLineSegments;
    isFatLineSegments(object: any): object is FatLineSegments;
    isLineSegments(object: any): object is LineSegments;
    isLine(object: any): object is Line;
    isPoints(object: any): object is Points;
    isSplat(object: any): object is Splat;
    isLight(obj: any): obj is Light;
    isSprite(obj: any): obj is Sprite;
    isInstanceMesh(obj: any): obj is InstanceMesh;
    isCamera3D(camera: any): camera is Camera3D;
    isPerspectiveCamera(camera: Camera3D): camera is PerspectiveCamera;
    isOrthographicCamera(camera: Camera3D): camera is OrthographicCamera;
    isBufferAttribute(item: any): item is BufferAttribute;
    isInstancedBufferAttribute(item: any): item is InstancedBufferAttribute;
    isAmbientLight(value: any): value is AmbientLight;
    isDirectionalLight(value: any): value is DirectionalLight;
    isSpotLight(value: any): value is SpotLight;
    isPointLight(value: any): value is PointLight;
    isSpriteMaterial(value: any): value is SpriteMaterial;
    isMeshBasicMaterial(value: any): value is MeshBasicMaterial;
    isMeshPhongMaterial(value: any): value is MeshPhongMaterial;
    isSourceTexture(value: any): value is SourceTexture;
} = BaseTypeAssert;

export interface IBasicBackgroundConfig {
    color?: Color;
    alpha?: number;
    texture?: SourceTexture | null;
}

export interface IEnvMapBackgroundConfig {
    texture?: SourceTexture;
    luma?: number;
    verticalRotation?: number;
    horizonRotation?: number;
    reverseVertical?: boolean;
    reverseHorizon?: boolean;
}

export interface IGradientBackgroundConfig {
    skyColor?: Color;
    groundColor?: Color;
}

export interface ISkyBackgroundConfig {
    enablePreSkyMap?: boolean;
    luminance?: number;
    turbidity?: number;
    rayleigh?: number;
    mieCoefficient?: number;
    mieDirectionalG?: number;
}

export interface IBackgroundPluginConfig {
    /**
     * @default `true`
     */
    enabled?: boolean;
    /**
     * up for background rendering, will effect ground and background
     * @default `Vector3(0.0, 0.0, 1.0)`
     */
    up?: Vector3;
    ground?: {
        /**
         * enable ground grid
         * @default `true`
         */
        enabled?: boolean;
        /**
         * default ground grid size
         * @default `1000000`
         */
        gridSize?: number;
        /**
         * grid A gap
         * @default `500`
         */
        gridGapSizeA?: number;
        /**
         * grid A color
         * @default `Color(1.0, 1.0, 1.0)`
         */
        colorA?: Color;
        /**
         * grid A line width
         * @default `1`
         */
        lineWidthA?: number;
        /**
         * grid B gap
         * @default `5000`
         */
        gridGapSizeB?: number;
        /**
         * grid B color
         * @default `Color(1.0, 1.0, 1.0)`
         */
        colorB?: Color;
        /**
         * grid B line width
         * @default `1`
         */
        lineWidthB?: number;
        /**
         * enable ground color shading, by default will only render noise for ground.
         * @default `false`
         */
        isGroundColorEnabled?: boolean;
        /**
         * ground color
         * @default `Color(0.7, 0.7, 0.7)`
         */
        groundColor?: Color;
    };
    background?: {
        /**
         * @default `BackgroundMode.BasicBackground`
         */
        active?: BackgroundMode;
        /**
         * basic color and texture
         * active by `BackgroundMode.BasicBackground`
         */
        basic?: IBasicBackgroundConfig;
        /**
         * sphere envmap
         * active by `BackgroundMode.EnvMapBackground`
         */
        envmap?: IEnvMapBackgroundConfig;
        /**
         * sphere gradient
         * active by `BackgroundMode.GradientBackground`
         */
        gradient?: IGradientBackgroundConfig;
        /**
         * sky box
         * active by `BackgroundMode.SkyBackground`
         */
        sky?: ISkyBackgroundConfig;
    };
}

export interface ICompositePluginConfig {
    enabled?: boolean;
    multiSamplingEnabled?: boolean;
    staticFrameCacheEnabled?: boolean;
}

export interface ISplattingPluginConfig {
    enabled?: boolean;
    /**
     * gaussian pack
     */
    pack?: {
        highPrecisionEnabled?: boolean;
        precalculateEnabled?: boolean;
        /**
         * Repack WebGL rendering textures in sorted order. Uses additional GPU memory and a repack pass.
         * @default `false`
         */
        repackEnabled?: boolean;
        cameraRelativeEnabled?: boolean;
        cameraRelativeUpdateDistanceThreshold?: number;
    };
    /**
     * gaussian raster
     */
    raster?: {
        mode?: __INTERNAL__.SplattingRenderMode;
        preBlurAmount?: number;
        blurAmount?: number;
        focalAdjustment?: number;
        maxStdDev?: number;
        maxPixelRadius?: number;
        detailCullingThreshold?: number;
        /**
         * Include Gaussian opacity in detail culling.
         * @default `false`
         */
        detailCullingAlphaEnabled?: boolean;
        selectedColor?: Vector4;
    };
    /**
     * Gaussian sorting. WebGL always uses stable sorting on the upper 24 bits of float32 depth keys.
     * @remarks
     * On cross-origin isolated pages, WebGL can share sort buffers and run WebAssembly SIMD across multiple workers.
     * Without isolation it uses transferable buffers. If WebAssembly initialization fails, the worker sorts in JavaScript.
     */
    sort?: {
        /**
         * Sort by distance from the camera instead of view-direction depth.
         * @default `false`
         */
        radial?: boolean;
        /**
         * @deprecated Ignored since 1.14.0. WebGL always uses stable 24-bit depth keys; remove this option.
         */
        highPrecisionEnabled?: boolean;
        minIntervalMs?: number;
        sortSplatDistance?: number;
        sortSplatCoorient?: number;
        sortCameraDistance?: number;
        sortCameraCoorient?: number;
        depthBias?: number;
    };
    /**
     * Offscreen composition and tone mapping before output.
     */
    composite?: {
        /**
         * Enable offscreen composition and tone mapping.
         * @default `false`
         */
        enabled?: boolean;
        /**
         * Use a 16-bit floating-point intermediate color buffer.
         * @default `false`
         */
        highPrecisionEnabled?: boolean;
        /** @default `ToneMapping.Linear` */
        toneMapping?: ToneMapping;
        /** @default `1` */
        exposure?: number;
    };
    /**
     * gaussian center highlight
     */
    highlightKernel?: {
        enabled?: boolean;
        size?: number;
        color?: number;
    };
}

export interface ITaaPluginConfig {
    /**
     * enabled static TAA
     * @default `true`
     */
    enabled?: boolean;
}

export interface IPipelineConfig {
    /**
     * background and ground
     */
    Background?: IBackgroundPluginConfig;
    /**
     * output Composite, used to optimize multi viewport rendering
     */
    Composite?: ICompositePluginConfig;
    /**
     * gaussian splatting
     */
    Splatting?: ISplattingPluginConfig;
    /**
     * static TAA
     */
    TAA?: ITaaPluginConfig;
}

export interface IViewerConfig {
    /**
     * pixel ratio used for rendering
     * @default `1.0`
     * @remarks
     * default the renderer will use physical pixel in rendering.
     * if `devicePixelRatio` is large on some device, will cause performance issue, could set it to `1 / devicePixelRatio`
     */
    pixelRatio?: number;
    /**
     * render pipeline config
     */
    pipeline?: IPipelineConfig;
}

export function createViewer(name: string, container: HTMLElement, config: EngineInitializeConfig) {
    return Application.getInstance().createViewer(name, container, config);
}

export function setViewerConfig(ctx: Viewer | Viewport, config: IViewerConfig) {
    const viewerConfig: __INTERNAL__.IViewerConfig = {};
    if (config.pixelRatio) {
        viewerConfig.canvas = {
            renderPixelRatio: config.pixelRatio,
        };
    }
    if (config.pipeline) {
        viewerConfig.effects = {
            __INTERNAL__: config.pipeline,
        };
    }
    originSetViewerConfig(viewerConfig, ctx.config);
}

export {
    InstancedBufferGeometry,
    CompressedSplat,
    SuperCompressedSplat,
    SogSplat,
    Events,
    Animation,
    SplatLoader,
    DracoLoader,
    GLTFLoader,
    SplatUtils,
};
