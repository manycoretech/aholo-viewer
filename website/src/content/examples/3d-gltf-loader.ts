/**
 * @file glTF 2.0 static model loader (`GLTFLoader.loadGLTF`).
 *
 * Loads a meter-scale `.glb` model in native glTF `+Y` up space, configures a procedural
 * sky backdrop with a noisy meter-scale ground grid, centers and grounds loaded models
 * along `+X`, and supports loading additional local `.glb` / `.gltf` files from Tweakpane.
 */
import {
    AmbientLight,
    BackgroundMode,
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

const DEFAULT_MODEL_URL = 'https://holo-cos.aholo3d.cn/aholo-opensource/page/model/soldier-static.5134ba75.glb';
const AUTO_ROTATE_SPEED = 0.6; // radians per second

export default async function runner({ renderer, control, loading, configPanel, signal }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Enable sky background and +Y up meter-scale ground grid with procedural surface noise.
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

    // 2. Tighten camera near/far planes for meter-scale glTF assets.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.05;
    camera.far = 2000;
    camera.updateProjectionMatrix();

    // 3. Set up three-point directional lighting (+Y up, +Z front) plus ambient fill.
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

    const loadedModels: Object3D[] = [];
    const tempSize = new Vector3();
    const tempCenter = new Vector3();
    const params = { autoRotate: true };
    let nextOffsetX = 0;

    /** Wrap a loaded model in a pivot, center horizontally, rest its base on y = 0, and lay out along +X. */
    function placeModel(model: Object3D): Object3D {
        const pivot = new Object3D();
        pivot.add(model);
        pivot.updateMatrixWorld(true);

        let halfWidth = 0.4;
        const bounds = pivot.getLocalBounds();
        if (!bounds.isEmpty()) {
            bounds.getSize(tempSize);
            bounds.getCenter(tempCenter);
            model.position.set(-tempCenter.x, -bounds.min.y, -tempCenter.z);
            halfWidth = Math.max(tempSize.x, 0.8) * 0.5;
        }

        const offsetX = loadedModels.length === 0 ? 0 : nextOffsetX + halfWidth + 0.4;
        pivot.position.set(offsetX, 0, 0);
        nextOffsetX = offsetX + halfWidth;
        pivot.updateMatrixWorld(true);
        return pivot;
    }

    /** Fit camera distance, clip planes, and orbit pivot to the model's world bounding box. */
    function frameModel(pivot: Object3D) {
        const bounds = pivot.getLocalBounds();
        if (bounds.isEmpty()) {
            camera.position.set(1.35, 1.25, 2.45);
            camera.lookAt(new Vector3(0, 0.86, 0));
            control.setOrbitCenter({ x: 0, y: 0.86, z: 0 });
            return;
        }

        const center = bounds.getCenter(new Vector3()).applyMatrix4(pivot.matrixWorld);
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

    /** Remove all loaded models from the scene and free their GPU buffers/textures. */
    function clearModels() {
        loadedModels.forEach(pivot => {
            scene.remove(pivot);
            disposeObjectTree(pivot);
        });
        loadedModels.length = 0;
        nextOffsetX = 0;
        renderer.render();
    }

    /** Parse a binary glTF/GLB buffer and mount it into the scene. */
    async function appendGltfBuffer(buffer: ArrayBuffer) {
        const gltf = await GLTFLoader.loadGLTF(buffer, { textureLoader: downloadTexture });
        if (signal.aborted) {
            disposeObjectTree(gltf.scene);
            throwIfAborted(signal);
        }

        const isFirst = loadedModels.length === 0;
        const pivot = placeModel(gltf.scene);
        scene.add(pivot);
        loadedModels.push(pivot);
        if (isFirst) {
            frameModel(pivot);
        }
        renderer.render();
    }

    // 4. Build Tweakpane controls for rotation and local glTF/GLB inspection.
    const pane = configPanel.createPane({ title: 'glTF Loader' });
    pane.addBinding(params, 'autoRotate', { label: 'Auto rotate' });
    pane.addButton({ title: 'Load .glb / .gltf' }).on('click', () => {
        pickGltfFile(async file => {
            loading.show(`Loading ${file.name}`);
            try {
                await appendGltfBuffer(await file.arrayBuffer());
            } finally {
                loading.hide();
            }
        });
    });
    pane.addButton({ title: 'Clear models' }).on('click', clearModels);

    // 5. Fetch and mount the default showcase model.
    loading.show('Loading glTF model');
    const response = await fetch(DEFAULT_MODEL_URL, { signal });
    if (!response.ok) {
        throw new Error(`glTF model: HTTP ${response.status}`);
    }
    const buffer = await response.arrayBuffer();
    throwIfAborted(signal);
    await appendGltfBuffer(buffer);
    loading.hide();

    // 6. Drive optional turntable rotation around +Y and camera orbit updates.
    renderer.frame(({ delta }) => {
        const cameraChanged = control.update(delta);
        if (params.autoRotate && loadedModels.length > 0) {
            for (const pivot of loadedModels) {
                pivot.rotation.y += delta * AUTO_ROTATE_SPEED;
            }
            return true;
        }
        return cameraChanged;
    });

    renderer.render();

    // 7. Dispose models and lighting on exit.
    return () => {
        clearModels();
        scene.removeObjects(lights);
        lights.forEach(light => light.destroy());
        lightTarget.destroy();
    };
}

function throwIfAborted(signal: AbortSignal) {
    if (signal.aborted) {
        throw new DOMException('The glTF loader sample load was aborted.', 'AbortError');
    }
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
