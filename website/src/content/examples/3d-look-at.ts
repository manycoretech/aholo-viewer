/**
 * @file Instanced mesh orientation tracking (`InstanceMesh` + `Object3D.lookAt`).
 *
 * Batches 500 cones into a single `InstanceMesh`, transforms a moving luminous
 * target orb into the instance container's local space via `Matrix4.getInverse`,
 * and aims every cone at the orb each frame (`+Y` up, meter-scale).
 */
import {
    AmbientLight,
    BackgroundMode,
    BufferAttribute,
    BufferGeometry,
    Color,
    DirectionalLight,
    InstanceMesh,
    Matrix4,
    Mesh,
    MeshBasicMaterial,
    MeshPhongMaterial,
    PerspectiveCamera,
    PointLight,
    setViewerConfig,
    Vector3,
} from '@manycore/aholo-viewer';
import type { RenderRuntime } from '../../client/render-runtime.js';

const CONE_COUNT = 500;
const MOTION_RADIUS = 4.5; // Target orbit amplitude (meters)
const CONE_SPREAD = 9.5; // Half-extent of cone cloud (meters)

export default async function runner({ renderer, control }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Configure a deep slate gradient background.
    setViewerConfig(viewer, {
        pipeline: {
            Background: {
                up: new Vector3(0, 1, 0),
                ground: { enabled: false },
                background: {
                    active: BackgroundMode.GradientBackground,
                    gradient: {
                        skyColor: new Color(0x162033),
                        groundColor: new Color(0x090d16),
                    },
                },
            },
        },
    });

    // 2. Frame the cone cluster in +Y up meter coordinates and enable orbit controls.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.1;
    camera.far = 500;
    camera.updateProjectionMatrix();
    camera.position.set(4, 8, 23);
    camera.lookAt(new Vector3(3.5, 0, 0));
    control.setOptions({
        enabled: true,
        useOrbit: true,
        orbitCenter: { x: 3.5, y: 0, z: 0 },
        moveSpeed: 10,
        panSpeed: 0.04,
        wheelSpeed: 0.04,
    });

    // 3. Set up cool directional rim lighting paired with a warm PointLight attached to the target orb.
    const ambientLight = new AmbientLight(0x94a3b8, 0.38);
    const keyLight = new DirectionalLight(0x60a5fa, 0.95);
    keyLight.position.set(12, 16, 14);
    const rimLight = new DirectionalLight(0x818cf8, 0.55);
    rimLight.position.set(-12, -8, -12);

    const ballGeometry = createSphereGeometry(0.45, 24);
    const ballMaterial = new MeshBasicMaterial({ color: 0xfde68a });
    const targetBall = new Mesh(ballGeometry, ballMaterial);
    const targetLight = new PointLight(0xf59e0b, 2.4, 24, 1);
    targetBall.add(targetLight);
    targetBall.position.set(3.5, 0, 0);

    // 4. Create 500 metallic cones sharing one geometry/material and batch them into an InstanceMesh.
    const coneGeometry = createPointingConeGeometry(0.18, 1, 24);
    const coneMaterial = new MeshPhongMaterial({
        color: 0xcbd5e1,
        specular: 0xf8fafc,
        shininess: 110,
    });

    const cones: Mesh[] = [];
    for (let i = 0; i < CONE_COUNT; i++) {
        const cone = new Mesh(coneGeometry, coneMaterial);
        cone.position.set(randSigned(CONE_SPREAD), randSigned(CONE_SPREAD), randSigned(CONE_SPREAD));
        cone.scale.z = rand(0.9, 2.6);
        cones.push(cone);
    }

    const instancedCones = new InstanceMesh(cones);
    // Offset the container so we explicitly demonstrate transforming world target -> local instance space.
    instancedCones.position.set(3.5, 0, 0);
    instancedCones.updateMatrixWorld(true);
    const inverseInstanceMatrix = new Matrix4().getInverse(instancedCones.matrixWorld);
    const localTarget = new Vector3();

    const freqX = 0.65;
    const freqY = 0.45;
    const freqZ = 0.85;

    // 5. Move the target orb along a 3D Lissajous curve and re-orient every instanced cone toward it.
    const updateTargets = (elapsedSec: number) => {
        targetBall.position.set(
            3.5 + Math.cos(elapsedSec * freqX) * MOTION_RADIUS,
            Math.sin(elapsedSec * freqY) * MOTION_RADIUS,
            Math.sin(elapsedSec * freqZ) * MOTION_RADIUS,
        );
        localTarget.copy(targetBall.position).applyMatrix4(inverseInstanceMatrix);
        for (let i = 0; i < cones.length; i++) {
            cones[i]!.lookAt(localTarget);
        }
        // Notify InstanceMesh to re-upload the updated per-instance transform buffer.
        instancedCones.notifySceneChange();
    };
    updateTargets(0);

    const sceneObjects = [ambientLight, keyLight, rimLight, targetBall, instancedCones];
    scene.add(sceneObjects);

    renderer.frame(({ time, delta }) => {
        control.update(delta);
        updateTargets(time * 0.001);
        return true;
    });

    renderer.render();

    // 6. Clean up scene nodes, child light, source cone transforms, and GPU resources.
    return () => {
        scene.removeObjects(sceneObjects);
        targetBall.removeAllChildren().forEach(child => child.destroy());
        for (const object of sceneObjects) {
            object.destroy();
        }
        for (const cone of cones) {
            cone.destroy();
        }
        for (const resource of [ballGeometry, ballMaterial, coneGeometry, coneMaterial]) {
            resource.destroy();
        }
    };
}

function rand(min: number, max: number) {
    return min + Math.random() * (max - min);
}

function randSigned(limit: number) {
    return rand(-limit, limit);
}

/** Closed cone pointing along +Z so `cone.lookAt(target)` aims the tip directly at the target. */
function createPointingConeGeometry(radius: number, height: number, segments = 24) {
    const halfHeight = height * 0.5;
    const positions: number[] = [];
    const normals: number[] = [];
    const indices: number[] = [];

    const slantLen = Math.hypot(height, radius) || 1;
    const radialN = height / slantLen;
    const axialN = radius / slantLen;

    // Side surface
    const apexIndex = 0;
    positions.push(0, 0, halfHeight);
    normals.push(0, 0, 1);

    for (let i = 0; i <= segments; i++) {
        const angle = (i / segments) * Math.PI * 2;
        const cos = Math.cos(angle);
        const sin = Math.sin(angle);
        positions.push(cos * radius, sin * radius, -halfHeight);
        normals.push(cos * radialN, sin * radialN, axialN);
    }

    for (let i = 1; i <= segments; i++) {
        indices.push(apexIndex, i, i + 1);
    }

    // Base cap facing -Z
    const baseCenterIndex = positions.length / 3;
    positions.push(0, 0, -halfHeight);
    normals.push(0, 0, -1);

    for (let i = 0; i <= segments; i++) {
        const angle = (i / segments) * Math.PI * 2;
        positions.push(Math.cos(angle) * radius, Math.sin(angle) * radius, -halfHeight);
        normals.push(0, 0, -1);
    }

    for (let i = 1; i <= segments; i++) {
        indices.push(baseCenterIndex, baseCenterIndex + i + 1, baseCenterIndex + i);
    }

    const geometry = new BufferGeometry();
    geometry.setIndex(indices);
    geometry.setAttribute('position', new BufferAttribute(new Float32Array(positions), 3));
    geometry.setAttribute('normal', new BufferAttribute(new Float32Array(normals), 3));
    geometry.computeBoundingSphere();
    return geometry;
}

/** UV sphere centered at the origin with outward unit normals. */
function createSphereGeometry(radius: number, segments = 24) {
    const positions: number[] = [];
    const normals: number[] = [];
    const indices: number[] = [];

    for (let y = 0; y <= segments; y++) {
        const theta = (y / segments) * Math.PI;
        const sinTheta = Math.sin(theta);
        const cosTheta = Math.cos(theta);
        for (let x = 0; x <= segments; x++) {
            const phi = (x / segments) * Math.PI * 2;
            const nx = -Math.cos(phi) * sinTheta;
            const ny = cosTheta;
            const nz = Math.sin(phi) * sinTheta;
            positions.push(nx * radius, ny * radius, nz * radius);
            normals.push(nx, ny, nz);
        }
    }

    const row = segments + 1;
    for (let y = 0; y < segments; y++) {
        for (let x = 0; x < segments; x++) {
            const a = x + row * y;
            const b = a + row;
            indices.push(a, b, a + 1, b, b + 1, a + 1);
        }
    }

    const geometry = new BufferGeometry();
    geometry.setIndex(indices);
    geometry.setAttribute('position', new BufferAttribute(new Float32Array(positions), 3));
    geometry.setAttribute('normal', new BufferAttribute(new Float32Array(normals), 3));
    geometry.computeBoundingSphere();
    return geometry;
}
