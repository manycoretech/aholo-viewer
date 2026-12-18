/**
 * @file Skeletal skinning & multi-clip animation blending (`Animation` + `GLTFLoader`).
 *
 * Demonstrates registering `Animation.AnimationPlugin`, binding a rigged glTF character's
 * `Skeleton` to an `AnimationMixer`, and blending separated external clip files
 * (`Idle`, `Walk`, `Run`) with live weight, speed, loop mode, and interpolation controls
 * in native glTF `+Y` up, meter-scale coordinates.
 */
import {
    AmbientLight,
    Animation,
    BackgroundMode,
    createViewerContext,
    DirectionalLight,
    downloadTexture,
    GLTFLoader,
    Object3D,
    PerspectiveCamera,
    setViewerConfig,
    TypeAssert,
    Vector3,
} from '@manycore/aholo-viewer';
import type { RenderRuntime } from '../../client/render-runtime.js';

const MODEL_BASE_URL = 'https://holo-cos.aholo3d.cn/aholo-opensource/page/model/';
const DEFAULT_MODEL_URL = `${MODEL_BASE_URL}soldier-model.6f44a148.glb`;
const DEFAULT_CLIPS = [
    { name: 'Idle', url: `${MODEL_BASE_URL}soldier-idle.47504c82.glb`, active: true, expanded: true },
    { name: 'Walk', url: `${MODEL_BASE_URL}soldier-walk.b1bba0d0.glb`, active: false, expanded: true },
    { name: 'Run', url: `${MODEL_BASE_URL}soldier-run.8199669b.glb`, active: false, expanded: false },
] as const;

type BoundSkinnedMesh = Parameters<Animation.AnimationPlugin['bindSkinned']>[0];
type ClipEntry = {
    label: string;
    clip: Animation.AnimationClip;
    action: Animation.AnimationAction;
    expanded: boolean;
};

export default async function runner({ renderer, control, loading, configPanel, signal }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Enable sky background and +Y up meter-scale ground grid with surface noise.
    setViewerConfig(viewer, {
        pipeline: {
            Background: {
                up: new Vector3(0, 1, 0),
                ground: {
                    enabled: true,
                    gridSize: 1000,
                    gridGapSizeA: 0.5,
                    gridGapSizeB: 5,
                    isGroundColorEnabled: false,
                },
                background: {
                    active: BackgroundMode.SkyBackground,
                },
            },
        },
    });

    // 2. Configure meter-scale camera clip planes and three-point character lighting.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.05;
    camera.far = 2000;
    camera.updateProjectionMatrix();

    const lightTarget = new Object3D();
    lightTarget.position.set(0, 0.9, 0);

    const ambientLight = new AmbientLight(0xffffff, 0.45);
    const keyLight = new DirectionalLight(0xffffff, 0.9);
    keyLight.position.set(1.5, 2.2, 1.8);
    keyLight.target = lightTarget;

    const fillLight = new DirectionalLight(0xdbeafe, 0.55);
    fillLight.position.set(-1.5, 1.4, 1.2);
    fillLight.target = lightTarget;

    const rimLight = new DirectionalLight(0xffffff, 0.5);
    rimLight.position.set(0, 1.8, -1.8);
    rimLight.target = lightTarget;

    const lights = [ambientLight, keyLight, fillLight, rimLight];
    scene.add(lights);

    // 3. Register AnimationPlugin so the viewer advances mixers and skinning matrices before each draw.
    const animationPlugin = new Animation.AnimationPlugin();
    animationPlugin.registerToViewer(createViewerContext(viewer));

    const boundSkinnedMeshes: BoundSkinnedMesh[] = [];
    const clipEntries: ClipEntry[] = [];
    let currentModel: Object3D | undefined;
    let activeMixer: Animation.AnimationMixer | undefined;
    let interpolation = Animation.InterpolationMode.Linear;

    /** Frame the rigged character from a 3/4 front angle and align orbit center with its torso. */
    function frameCharacter(model: Object3D) {
        model.updateMatrixWorld(true);
        const bounds = model.getLocalBounds();
        if (bounds.isEmpty()) {
            camera.position.set(1.35, 1.25, 2.45);
            camera.lookAt(new Vector3(0, 0.9, 0));
            control.setOrbitCenter({ x: 0, y: 0.9, z: 0 });
            return;
        }

        const center = bounds.getCenter(new Vector3()).applyMatrix4(model.matrixWorld);
        const size = bounds.getSize(new Vector3());
        const maxDim = Math.max(size.x, size.y, size.z, 0.5);
        const distance = maxDim * 1.55;

        camera.near = Math.max(0.01, Math.min(10, distance / 100));
        camera.far = Math.max(1000, distance * 200);
        camera.updateProjectionMatrix();
        camera.position.set(center.x + distance * 0.5, center.y + maxDim * 0.22, center.z + distance * 0.92);
        camera.lookAt(center);
        control.setOptions({
            enabled: true,
            useOrbit: true,
            orbitCenter: { x: center.x, y: center.y, z: center.z },
            moveSpeed: Math.max(1, maxDim * 1.5),
            panSpeed: 0.004,
            wheelSpeed: 0.004,
        });
    }

    /** Unbind all skinned meshes, detach the mixer, and release the current character's GPU resources. */
    function clearCurrentCharacter() {
        boundSkinnedMeshes.forEach(mesh => animationPlugin.unbindSkinned(mesh));
        boundSkinnedMeshes.length = 0;

        if (activeMixer) {
            animationPlugin.remove(activeMixer);
            activeMixer = undefined;
        }

        if (currentModel) {
            scene.remove(currentModel);
            disposeObjectTree(currentModel);
            currentModel = undefined;
        }

        clipEntries.length = 0;
    }

    /** Create an AnimationMixer, bind every parsed Skeleton/SkinnedMesh pair, and mount the model. */
    function mountRiggedScene(gltf: GLTFLoader.ParseResult): Animation.AnimationMixer {
        clearCurrentCharacter();

        const mixer = new Animation.AnimationMixer(gltf.scene);
        gltf.skeletons.forEach((skinnedMeshes, skeletonInfo) => {
            const skeleton = new Animation.Skeleton(skeletonInfo.bones, skeletonInfo.inverseBindMatrices);
            skinnedMeshes.forEach(skinnedMesh => {
                animationPlugin.bindSkinned(skinnedMesh, skeleton, mixer);
                boundSkinnedMeshes.push(skinnedMesh);
            });
        });

        animationPlugin.add(mixer);
        scene.add(gltf.scene);
        currentModel = gltf.scene;
        activeMixer = mixer;
        frameCharacter(gltf.scene);
        return mixer;
    }

    /** Bind parsed animation clips onto `mixer` and record them for Tweakpane controls. */
    function registerClips(
        mixer: Animation.AnimationMixer,
        clips: Animation.AnimationClip[],
        label: string,
        options: { active?: boolean; onlyFirst?: boolean; expanded?: boolean } = {},
    ) {
        const selected = options.onlyFirst ? clips.slice(0, 1) : clips;
        selected.forEach((clip, index) => {
            clip.tracks.forEach(track => {
                track.interpolation = interpolation;
            });
            const action = mixer.clipAction(clip);
            action.active = options.active ?? index === 0;
            const entryLabel = selected.length === 1 ? label : clip.name || `${label} #${index + 1}`;
            clipEntries.push({
                label: entryLabel,
                clip,
                action,
                expanded: options.expanded ?? index === 0,
            });
        });
    }

    /** Rebuild Tweakpane folders whenever the active character or clip list changes. */
    function rebuildConfigPane() {
        const pane = configPanel.createPane({ title: 'Skeleton' });
        const globalParams = { interpolation };

        pane.addBinding(globalParams, 'interpolation', {
            label: 'Interpolation',
            options: {
                Discrete: Animation.InterpolationMode.Discrete,
                Linear: Animation.InterpolationMode.Linear,
                Smooth: Animation.InterpolationMode.Smooth,
            },
        }).on('change', ({ value }) => {
            interpolation = value;
            clipEntries.forEach(({ clip }) => {
                clip.tracks.forEach(track => {
                    track.interpolation = value;
                });
            });
        });

        clipEntries.forEach(({ label, action, expanded }) => {
            const folder = pane.addFolder({ title: label, expanded });
            const state = {
                active: action.active,
                weight: action.weight,
                speed: action.speed,
                loop: Animation.Loop.Repeat,
            };

            folder.addBinding(state, 'active', { label: 'Active' }).on('change', ({ value }) => {
                if (value) {
                    // Restart from frame 0 rather than resuming a finished clip.
                    action.reset();
                    action.active = true;
                } else {
                    action.active = false;
                }
            });
            folder
                .addBinding(state, 'weight', { label: 'Weight', min: 0, max: 1, step: 0.01 })
                .on('change', ({ value }) => {
                    action.weight = value;
                });
            folder
                .addBinding(state, 'speed', { label: 'Speed', min: -3, max: 3, step: 0.05 })
                .on('change', ({ value }) => {
                    action.speed = value;
                });
            folder
                .addBinding(state, 'loop', {
                    label: 'Loop',
                    options: {
                        Once: Animation.Loop.Once,
                        Repeat: Animation.Loop.Repeat,
                        PingPong: Animation.Loop.PingPong,
                    },
                })
                .on('change', ({ value }) => {
                    action.setLoop(value, value === Animation.Loop.Once ? 1 : Infinity);
                    if (action.active && action.paused) {
                        action.reset();
                        action.active = true;
                    } else {
                        action.paused = false;
                    }
                });
        });

        // Allow loading custom combined models or appending external animation clips.
        const ioFolder = pane.addFolder({ title: 'Load Local glTF', expanded: false });
        ioFolder.addButton({ title: 'Load rigged .glb' }).on('click', () => {
            pickGltfFile(async file => {
                loading.show(`Loading ${file.name}`);
                try {
                    const gltf = await GLTFLoader.loadGLTF(await file.arrayBuffer(), {
                        textureLoader: downloadTexture,
                    });
                    if (signal.aborted) {
                        disposeObjectTree(gltf.scene);
                        return;
                    }
                    const mixer = mountRiggedScene(gltf);
                    if (gltf.animations.length > 0) {
                        registerClips(mixer, gltf.animations, stripExtension(file.name), { active: true });
                    }
                    rebuildConfigPane();
                } finally {
                    loading.hide();
                }
            });
        });
        ioFolder.addButton({ title: 'Append animation .glb' }).on('click', () => {
            if (!activeMixer) {
                return;
            }
            const targetMixer = activeMixer;
            pickGltfFile(async file => {
                loading.show(`Loading ${file.name}`);
                try {
                    const gltf = await GLTFLoader.loadGLTF(await file.arrayBuffer(), {
                        textureLoader: downloadTexture,
                    });
                    if (signal.aborted || activeMixer !== targetMixer) {
                        disposeObjectTree(gltf.scene);
                        return;
                    }
                    if (gltf.animations.length > 0) {
                        registerClips(targetMixer, gltf.animations, stripExtension(file.name), { active: false });
                        rebuildConfigPane();
                    }
                    // Only the parsed animation clips are needed; discard the clip file's scene nodes.
                    disposeObjectTree(gltf.scene);
                } finally {
                    loading.hide();
                }
            });
        });
    }

    // 4. Fetch the base rigged character and three external animation clips in parallel.
    loading.show('Loading skeleton & clips');
    const [modelBuffer, ...clipBuffers] = await Promise.all([
        fetchArrayBuffer(DEFAULT_MODEL_URL, signal),
        ...DEFAULT_CLIPS.map(item => fetchArrayBuffer(item.url, signal)),
    ]);
    throwIfAborted(signal);

    const modelGltf = await GLTFLoader.loadGLTF(modelBuffer, { textureLoader: downloadTexture });
    if (signal.aborted) {
        disposeObjectTree(modelGltf.scene);
        throwIfAborted(signal);
    }

    const mixer = mountRiggedScene(modelGltf);
    for (let i = 0; i < DEFAULT_CLIPS.length; i++) {
        const spec = DEFAULT_CLIPS[i]!;
        const clipGltf = await GLTFLoader.loadGLTF(clipBuffers[i]!, { textureLoader: downloadTexture });
        if (signal.aborted) {
            disposeObjectTree(clipGltf.scene);
            throwIfAborted(signal);
        }
        registerClips(mixer, clipGltf.animations, spec.name, {
            onlyFirst: true,
            active: spec.active,
            expanded: spec.expanded,
        });
        disposeObjectTree(clipGltf.scene);
    }

    rebuildConfigPane();
    loading.hide();

    // 5. Render continuously so AnimationPlugin updates bones and skinned meshes every frame.
    renderer.frame(({ delta }) => {
        control.update(delta);
        return true;
    });

    renderer.render();

    // 6. Unbind skeletons, remove mixer, and destroy lights/meshes on exit.
    return () => {
        clearCurrentCharacter();
        scene.removeObjects(lights);
        lights.forEach(light => light.destroy());
        lightTarget.destroy();
    };
}

function throwIfAborted(signal: AbortSignal) {
    if (signal.aborted) {
        throw new DOMException('The skeleton animation sample load was aborted.', 'AbortError');
    }
}

async function fetchArrayBuffer(url: string, signal: AbortSignal): Promise<ArrayBuffer> {
    const response = await fetch(url, { signal });
    if (!response.ok) {
        throw new Error(`glTF resource: HTTP ${response.status}`);
    }
    return response.arrayBuffer();
}

function stripExtension(fileName: string) {
    return fileName.replace(/\.(glb|gltf)$/i, '');
}

/** Traverse a glTF scene tree to free owned mesh GPU resources before destroying nodes. */
function disposeObjectTree(root: Object3D) {
    root.traverse(node => {
        if (TypeAssert.isMesh(node)) {
            node.freeAllGpuResourceOwned();
        }
    });
    root.destroy();
}

function pickGltfFile(onSelect: (file: File) => void) {
    const input = document.createElement('input');
    input.type = 'file';
    input.accept = '.glb,.gltf';
    input.onchange = () => {
        const file = input.files?.[0];
        if (file) {
            void onSelect(file);
        }
    };
    input.click();
}
