/**
 * @file Procedural BufferGeometry & textured triangle clouds.
 *
 * Demonstrates building non-indexed `BufferGeometry` attributes (`position`, `normal`, `uv`),
 * loading remote textures with `downloadTexture`, and animating meshes in an OpenGL
 * `+Y` up, meter-scale coordinate space.
 */
import type { RenderRuntime } from '../../client/render-runtime.js';
import {
    AmbientLight,
    BufferAttribute,
    BufferGeometry,
    downloadTexture,
    Mesh,
    MeshPhongMaterial,
    PerspectiveCamera,
    Side,
    Vector3,
} from '@manycore/aholo-viewer';

const TEXTURE_BASE_URL = 'https://holo-cos.aholo3d.cn/aholo-opensource/page/texture/';
const TEXTURE_URLS = [`${TEXTURE_BASE_URL}grasslight-big.e8cc62ea.jpg`, `${TEXTURE_BASE_URL}lavatile.52fa1c03.jpg`];

export default async function runner({ renderer, control, loading, signal }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Configure perspective camera and orbit controls in +Y up, meter-scale space.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.1;
    camera.far = 200;
    camera.updateProjectionMatrix();
    camera.position.set(10, 8, 10);
    camera.lookAt(new Vector3(0, 0, 0));
    control.setOptions({
        enabled: true,
        useOrbit: true,
        orbitCenter: { x: 0, y: 0, z: 0 },
        moveSpeed: 4,
        panSpeed: 0.02,
        wheelSpeed: 0.02,
    });

    const ambientLight = new AmbientLight(0xffffff, 1);

    // 2. Download textures in parallel and guard against session abort before allocating meshes.
    loading.show('Loading textures');
    const textures = await Promise.all(TEXTURE_URLS.map(url => downloadTexture(url)));
    if (signal.aborted) {
        textures.forEach(texture => texture.destroy());
        ambientLight.destroy();
        throw new DOMException('The 3D buffer geometry sample load was aborted.', 'AbortError');
    }

    // 3. Create one randomized double-sided triangle cloud per texture.
    const geometries = textures.map(() => createGeometry());
    const materials = textures.map(texture => new MeshPhongMaterial({ texture, side: Side.DoubleSide }));
    const meshes = geometries.map((geometry, index) => new Mesh(geometry, materials[index]!));
    const sceneObjects = [ambientLight, ...meshes];
    scene.add(sceneObjects);

    // 4. Slowly spin both triangle clouds around the vertical +Y axis.
    renderer.frame(({ time, delta }) => {
        control.update(delta);
        const elapsedSec = time * 0.001;
        meshes.forEach(mesh => {
            mesh.rotation.y = elapsedSec / 4;
        });
        return true;
    });

    renderer.render();
    loading.hide();

    // 5. Remove scene nodes and release GPU resources when leaving the example.
    return () => {
        scene.removeObjects(sceneObjects);
        for (const object of sceneObjects) {
            object.destroy();
        }
        for (const resource of [...geometries, ...materials, ...textures]) {
            resource.destroy();
        }
    };
}

const TRIANGLE_COUNT = 4000;
const FIELD_SIZE = 10; // 10m cube span
const TRIANGLE_SIZE = 0.4; // 0.4m jitter around each triangle center
const randomOffset = (span: number) => (Math.random() - 0.5) * span;

/** Build a non-indexed BufferGeometry containing `TRIANGLE_COUNT` scattered triangles. */
function createGeometry() {
    const positions = new Float32Array(TRIANGLE_COUNT * 9);
    const normals = new Float32Array(TRIANGLE_COUNT * 9);
    const uvs = new Float32Array(TRIANGLE_COUNT * 6);

    for (let i = 0; i < TRIANGLE_COUNT; i++) {
        const cx = randomOffset(FIELD_SIZE);
        const cy = randomOffset(FIELD_SIZE);
        const cz = randomOffset(FIELD_SIZE);

        for (let j = 0; j < 3; j++) {
            const x = cx + randomOffset(TRIANGLE_SIZE);
            const y = cy + randomOffset(TRIANGLE_SIZE);
            const z = cz + randomOffset(TRIANGLE_SIZE);
            // Unit radial normal pointing outward from the origin.
            const invLen = 1 / (Math.hypot(x, y, z) || 1);
            positions[i * 9 + j * 3 + 0] = x;
            positions[i * 9 + j * 3 + 1] = y;
            positions[i * 9 + j * 3 + 2] = z;
            normals[i * 9 + j * 3 + 0] = x * invLen;
            normals[i * 9 + j * 3 + 1] = y * invLen;
            normals[i * 9 + j * 3 + 2] = z * invLen;
        }

        // Map the 3 triangle vertices to UV corners (0, 0), (0.5, 1), and (1, 0).
        uvs[i * 6 + 2] = 0.5;
        uvs[i * 6 + 3] = 1;
        uvs[i * 6 + 4] = 1;
    }

    const geometry = new BufferGeometry();
    geometry.setAttribute('position', new BufferAttribute(positions, 3));
    geometry.setAttribute('normal', new BufferAttribute(normals, 3));
    geometry.setAttribute('uv', new BufferAttribute(uvs, 2));
    geometry.computeBoundingSphere();
    return geometry;
}
