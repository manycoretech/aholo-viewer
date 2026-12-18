/**
 * @file Dynamic multi-PointLight shading over a textured floor and 3,000 Phong toruses.
 *
 * Demonstrates multiple colored `PointLight` sources with distance attenuation,
 * procedural indexed surface geometries (plane, sphere, torus), and specular highlights
 * in an OpenGL `+Y` up, meter-scale coordinate system.
 */
import {
    BufferAttribute,
    BufferGeometry,
    DirectionalLight,
    downloadTexture,
    Mesh,
    MeshBasicMaterial,
    MeshPhongMaterial,
    PerspectiveCamera,
    PointLight,
    Vector3,
} from '@manycore/aholo-viewer';
import type { RenderRuntime } from '../../client/render-runtime.js';

const FLOOR_TEXTURE_URL = 'https://holo-cos.aholo3d.cn/aholo-opensource/page/texture/disturb.76f1cbca.jpg';

export default async function runner({ renderer, control, loading, signal }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Set meter-scale frustum bounds before framing the scene.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.1;
    camera.far = 1000;
    camera.updateProjectionMatrix();

    // 2. Load the floor texture and clean it up immediately if the session was aborted.
    loading.show('Loading floor texture');
    const floorTexture = await downloadTexture(FLOOR_TEXTURE_URL);
    if (signal.aborted) {
        floorTexture.destroy();
        throwIfAborted(signal);
    }

    // Low-angle fill light keeps distant toruses readable without causing top-down floor glare.
    const directionalLight = new DirectionalLight(0xffffff, 0.2);
    directionalLight.position.set(0, 0.15, 1);

    // 3. Create the glossy XZ ground plane at y = -2m.
    const floorGeometry = createPlaneGeometry(FLOOR_SIZE);
    const floorMaterial = new MeshPhongMaterial({
        specular: 0xffffff,
        shininess: 500,
        texture: floorTexture,
    });
    const floor = new Mesh(floorGeometry, floorMaterial);
    floor.position.set(0, -2, 0);

    // 4. Create six colored point lights (30m cutoff radius) with emissive indicator bulbs.
    const bulbGeometry = createSphereGeometry(0.3);
    const bulbMaterials = LIGHT_COLORS.map(color => new MeshBasicMaterial({ color }));
    const pointLights = LIGHT_COLORS.map((color, i) => {
        const light = new PointLight(color, 2.5, 30, 1);
        light.add(new Mesh(bulbGeometry, bulbMaterials[i]!));
        return light;
    });

    // 5. Scatter 3,000 shared-geometry specular toruses across a 200m x 200m field above the floor.
    const geometry = createTorusGeometry(0.5, 0.15);
    const material = new MeshPhongMaterial({ specular: 0xffffff, shininess: 100 });
    const meshList = Array.from({ length: OBJECT_COUNT }, () => {
        const mesh = new Mesh(geometry, material);
        mesh.position.set(randSigned(100), rand(2, 20), randSigned(100));
        mesh.rotation.set(rand(0, Math.PI), rand(0, Math.PI), 0);
        return mesh;
    });

    // Orbit lights symmetrically in the XZ plane at y = 0m so color pools stay centered.
    const updateLights = (elapsedSec: number) => {
        pointLights.forEach((light, i) => {
            const baseAngle = (i / pointLights.length) * TAU;
            const angle = baseAngle + elapsedSec * 0.12;
            const radius = 20 + Math.sin(elapsedSec * 0.45 + baseAngle) * 16;
            light.position.set(Math.cos(angle) * radius, 0, Math.sin(angle) * radius);
        });
    };
    updateLights(0);

    const sceneObjects = [directionalLight, floor, ...pointLights, ...meshList];
    scene.add(sceneObjects);

    // 6. Frame the scene from an elevated oblique view and enable orbit navigation.
    camera.position.set(0, 88, 26);
    camera.lookAt(new Vector3(0, 0, 0));
    camera.updateMatrixWorld(true);
    control.setOptions({
        enabled: true,
        useOrbit: true,
        orbitCenter: { x: 0, y: 0, z: 0 },
        moveSpeed: 20,
        panSpeed: 0.12,
        wheelSpeed: 0.08,
    });

    loading.hide();

    renderer.frame(({ time, delta }) => {
        control.update(delta);
        updateLights(time * 0.001);
        return true;
    });

    renderer.render();

    // 7. Dispose scene graph nodes, child indicator bulbs, and all shared GPU resources.
    return () => {
        scene.removeObjects(sceneObjects);
        pointLights.flatMap(light => light.removeAllChildren()).forEach(child => child.destroy());

        for (const object of sceneObjects) {
            object.destroy();
        }
        for (const resource of [
            floorGeometry,
            floorMaterial,
            bulbGeometry,
            ...bulbMaterials,
            geometry,
            material,
            floorTexture,
        ]) {
            resource.destroy();
        }
    };
}

function throwIfAborted(signal: AbortSignal) {
    if (signal.aborted) {
        throw new DOMException('The 3D point light sample load was aborted.', 'AbortError');
    }
}

const TAU = Math.PI * 2;
const FLOOR_SIZE = 200; // 200m x 200m floor
const OBJECT_COUNT = 3000;
const LIGHT_COLORS = [0xff0040, 0x0040ff, 0x80ff80, 0xffaa00, 0x00ffaa, 0xff1100];

function rand(min: number, max: number) {
    return min + Math.random() * (max - min);
}

const randSigned = (limit: number) => rand(-limit, limit);

/** Build an indexed parametric surface grid with CCW outward winding. */
function createSurfaceGeometry(
    widthSegments: number,
    heightSegments: number,
    sample: (u: number, v: number) => [number, number, number, number, number, number],
): BufferGeometry {
    const positions: number[] = [];
    const normals: number[] = [];
    const uvs: number[] = [];
    const indices: number[] = [];

    for (let y = 0; y <= heightSegments; y++) {
        for (let x = 0; x <= widthSegments; x++) {
            const u = x / widthSegments;
            const v = y / heightSegments;
            const [px, py, pz, nx, ny, nz] = sample(u, v);
            positions.push(px, py, pz);
            normals.push(nx, ny, nz);
            uvs.push(u, 1 - v);
        }
    }

    const row = widthSegments + 1;
    for (let y = 0; y < heightSegments; y++) {
        for (let x = 0; x < widthSegments; x++) {
            const a = x + row * y;
            const b = a + row;
            indices.push(a, b, a + 1, b, b + 1, a + 1);
        }
    }

    const geometry = new BufferGeometry();
    geometry.setIndex(indices);
    geometry.setAttribute('position', new BufferAttribute(new Float32Array(positions), 3));
    geometry.setAttribute('normal', new BufferAttribute(new Float32Array(normals), 3));
    geometry.setAttribute('uv', new BufferAttribute(new Float32Array(uvs), 2));
    geometry.computeBoundingSphere();
    return geometry;
}

/** Horizontal XZ plane facing +Y. */
function createPlaneGeometry(size: number) {
    return createSurfaceGeometry(1, 1, (u, v) => [(u - 0.5) * size, 0, (v - 0.5) * size, 0, 1, 0]);
}

/** UV sphere centered at the origin with outward unit normals. */
function createSphereGeometry(radius: number, segments = 18) {
    return createSurfaceGeometry(segments, segments, (u, v) => {
        const phi = u * TAU;
        const theta = v * Math.PI;
        const sinTheta = Math.sin(theta);
        const x = -Math.cos(phi) * sinTheta;
        const y = Math.cos(theta);
        const z = Math.sin(phi) * sinTheta;
        return [x * radius, y * radius, z * radius, x, y, z];
    });
}

/** Torus lying in the XZ plane with +Y as its symmetry axis. */
function createTorusGeometry(radius: number, tube: number, segments = 18) {
    return createSurfaceGeometry(segments, segments, (u, v) => {
        const phi = u * TAU;
        const theta = v * TAU;
        const cosPhi = Math.cos(phi);
        const sinPhi = Math.sin(phi);
        const cosTheta = Math.cos(theta);
        const sinTheta = Math.sin(theta);
        const nx = cosTheta * cosPhi;
        const nz = cosTheta * sinPhi;
        return [
            (radius + tube * cosTheta) * cosPhi,
            tube * sinTheta,
            (radius + tube * cosTheta) * sinPhi,
            nx,
            sinTheta,
            nz,
        ];
    });
}
