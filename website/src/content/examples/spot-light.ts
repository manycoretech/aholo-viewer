/**
 * @file Animated multi-SpotLight cones aiming across a center cube and floor.
 *
 * Demonstrates three colored `SpotLight` sources (each with its own cone angle and
 * penumbra) smoothly interpolating between random poses in an OpenGL `+Y` up,
 * meter-scale scene while tracking target points with `lookAt`.
 */
import {
    AmbientLight,
    BackgroundMode,
    BufferAttribute,
    BufferGeometry,
    Color,
    Mesh,
    MeshBasicMaterial,
    MeshPhongMaterial,
    PerspectiveCamera,
    setViewerConfig,
    Side,
    SpotLight,
    Vector3,
} from '@manycore/aholo-viewer';
import type { RenderRuntime } from '../../client/render-runtime.js';

const CYCLE_SECONDS = 5;
const HOLD_SECONDS = 2;
const MOVE_SECONDS = CYCLE_SECONDS - HOLD_SECONDS;

// Three evenly separated sectors (120 deg apart) prevent initial beam overlap.
const SPOT_LIGHT_SPECS = [
    { color: 0xff7f00, angle: Math.PI / 5.5, sector: 0 },
    { color: 0x00ff7f, angle: Math.PI / 5, sector: (Math.PI * 2) / 3 },
    { color: 0x8b5cf6, angle: Math.PI / 4.5, sector: (Math.PI * 4) / 3 },
] as const;

export default async function runner({ renderer, control }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Set a dark neutral background so colored spotlight pools read clearly.
    setViewerConfig(viewer, {
        pipeline: {
            Background: {
                up: new Vector3(0, 1, 0),
                ground: { enabled: false },
                background: {
                    active: BackgroundMode.BasicBackground,
                    basic: { color: new Color(0x161b24) },
                },
            },
        },
    });

    // 2. Configure +Y up camera and orbit controls around the center cube.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.1;
    camera.far = 500;
    camera.updateProjectionMatrix();
    camera.position.set(11, 9.5, 13);
    camera.lookAt(new Vector3(0, 1.5, 0));
    control.setOptions({
        enabled: true,
        useOrbit: true,
        orbitCenter: { x: 0, y: 1.5, z: 0 },
        moveSpeed: 8,
        panSpeed: 0.03,
        wheelSpeed: 0.025,
    });

    // 3. Build ambient fill, floor plane (y = 0m), and floating showcase cube (y = 2.2m).
    const ambientLight = new AmbientLight(0x94a3b8, 0.25);

    const floorGeometry = createPlaneGeometry(100);
    const floorMaterial = new MeshPhongMaterial({ color: 0xb8c2d0, specular: 0x555555, shininess: 35 });
    const floor = new Mesh(floorGeometry, floorMaterial);

    const boxGeometry = createBoxGeometry(2.2, 2.2, 2.2);
    const boxMaterial = new MeshPhongMaterial({ color: 0xf1f5f9, specular: 0xffffff, shininess: 90 });
    const box = new Mesh(boxGeometry, boxMaterial);
    box.position.set(0, 2.2, 0);
    box.rotation.set(0, Math.PI / 6, 0);

    // 4. Create three animated spotlights with matching cone lamp indicators.
    const spotLights = SPOT_LIGHT_SPECS.map(
        spec => new AnimatedSpotLight(spec.color, 1.8, 30, spec.angle, 0.35, 1, spec.sector),
    );
    spotLights.forEach(item => item.setCurrentPosition(0));

    const sceneObjects = [ambientLight, floor, box, ...spotLights.flatMap(item => [item.light, item.lampMesh])];
    scene.add(sceneObjects);

    let cycleIndex = 0;

    // 5. Rotate the cube and ease each spotlight between poses (3s move + 2s hold per cycle).
    renderer.frame(({ time, delta }) => {
        control.update(delta);
        const elapsedSec = time * 0.001;
        box.rotation.y = Math.PI / 6 + elapsedSec * 0.25;

        const currentCycle = Math.floor(elapsedSec / CYCLE_SECONDS);
        if (currentCycle > cycleIndex) {
            cycleIndex = currentCycle;
            spotLights.forEach(item => item.advanceTarget());
        }

        const cycleTime = elapsedSec - currentCycle * CYCLE_SECONDS;
        if (cycleTime <= MOVE_SECONDS) {
            const t = Math.min(1, cycleTime / MOVE_SECONDS);
            const smooth = t * t * (3 - 2 * t);
            spotLights.forEach(item => item.setCurrentPosition(smooth));
        }

        return true;
    });

    renderer.render();

    // 6. Remove scene objects and destroy all created GPU buffers/materials.
    return () => {
        scene.removeObjects(sceneObjects);
        for (const object of sceneObjects) {
            object.destroy();
        }
        for (const resource of [
            floorGeometry,
            floorMaterial,
            boxGeometry,
            boxMaterial,
            ...spotLights.flatMap(item => [item.lampGeometry, item.lampMaterial]),
        ]) {
            resource.destroy();
        }
    };
}

/** Pairs a `SpotLight` with a visual cone emitter and manages smooth pose transitions. */
class AnimatedSpotLight {
    readonly light: SpotLight;
    readonly lampGeometry: BufferGeometry;
    readonly lampMaterial: MeshBasicMaterial;
    readonly lampMesh: Mesh;

    private readonly fromPos = new Vector3();
    private readonly toPos = new Vector3();
    private readonly fromAim = new Vector3();
    private readonly toAim = new Vector3();
    private readonly currentAim = new Vector3();
    private readonly sector: number;

    constructor(
        color: number,
        intensity: number,
        distance: number,
        angle: number,
        penumbra: number,
        decay: number,
        sector: number,
    ) {
        this.sector = sector;
        this.light = new SpotLight(color, intensity, distance, angle, penumbra, decay);
        // SpotLight defaults to +Z up; override to +Y up so lookAt stays aligned with the scene.
        this.light.up.set(0, 1, 0);
        // Enable rotation mode so `light.lookAt(...)` directly controls beam direction.
        this.light.isRotationModeOn = true;

        this.lampGeometry = createLampConeGeometry(Math.tan(angle) * 0.65, 0.85, 32);
        this.lampMaterial = new MeshBasicMaterial({ color, side: Side.DoubleSide });
        this.lampMesh = new Mesh(this.lampGeometry, this.lampMaterial);

        this.pickPose(this.fromPos, this.fromAim, true);
        this.pickPose(this.toPos, this.toAim, false);
    }

    setCurrentPosition(ratio: number) {
        const x = this.fromPos.x + (this.toPos.x - this.fromPos.x) * ratio;
        const y = this.fromPos.y + (this.toPos.y - this.fromPos.y) * ratio;
        const z = this.fromPos.z + (this.toPos.z - this.fromPos.z) * ratio;
        this.currentAim.set(
            this.fromAim.x + (this.toAim.x - this.fromAim.x) * ratio,
            this.fromAim.y + (this.toAim.y - this.fromAim.y) * ratio,
            this.fromAim.z + (this.toAim.z - this.fromAim.z) * ratio,
        );
        this.light.position.set(x, y, z);
        this.lampMesh.position.set(x, y, z);
        this.light.lookAt(this.currentAim);
        this.lampMesh.lookAt(this.currentAim);
    }

    advanceTarget() {
        this.fromPos.copy(this.toPos);
        this.fromAim.copy(this.toAim);
        this.pickPose(this.toPos, this.toAim, false);
    }

    private pickPose(position: Vector3, aim: Vector3, initial: boolean) {
        const theta = initial ? this.sector + 0.35 : this.sector + rand(-0.9, 0.9);
        const radius = initial ? 8.5 : rand(6.5, 11.5);
        const height = initial ? 7.5 : rand(6, 11);
        position.set(Math.cos(theta) * radius, height, Math.sin(theta) * radius);

        const aimRadius = initial ? 2.4 : rand(0.8, 3.2);
        const aimAngle = theta + Math.PI + rand(-0.35, 0.35);
        aim.set(Math.cos(aimAngle) * aimRadius, 0.4, Math.sin(aimAngle) * aimRadius);
    }
}

function rand(min: number, max: number) {
    return min + Math.random() * (max - min);
}

/** Horizontal XZ plane facing +Y with CCW winding. */
function createPlaneGeometry(size: number) {
    const h = size * 0.5;
    const positions = new Float32Array([-h, 0, -h, h, 0, -h, -h, 0, h, h, 0, h]);
    const normals = new Float32Array([0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0]);
    const uvs = new Float32Array([0, 1, 1, 1, 0, 0, 1, 0]);

    const geometry = new BufferGeometry();
    geometry.setIndex([0, 2, 1, 2, 3, 1]);
    geometry.setAttribute('position', new BufferAttribute(positions, 3));
    geometry.setAttribute('normal', new BufferAttribute(normals, 3));
    geometry.setAttribute('uv', new BufferAttribute(uvs, 2));
    geometry.computeBoundingSphere();
    return geometry;
}

/** Axis-aligned box with flat outward normals per face. */
function createBoxGeometry(width: number, height: number, depth: number) {
    const hx = width * 0.5;
    const hy = height * 0.5;
    const hz = depth * 0.5;

    const faces: Array<{ normal: [number, number, number]; corners: [number, number, number][] }> = [
        {
            normal: [1, 0, 0],
            corners: [
                [hx, -hy, hz],
                [hx, -hy, -hz],
                [hx, hy, -hz],
                [hx, hy, hz],
            ],
        },
        {
            normal: [-1, 0, 0],
            corners: [
                [-hx, -hy, -hz],
                [-hx, -hy, hz],
                [-hx, hy, hz],
                [-hx, hy, -hz],
            ],
        },
        {
            normal: [0, 1, 0],
            corners: [
                [-hx, hy, hz],
                [hx, hy, hz],
                [hx, hy, -hz],
                [-hx, hy, -hz],
            ],
        },
        {
            normal: [0, -1, 0],
            corners: [
                [-hx, -hy, -hz],
                [hx, -hy, -hz],
                [hx, -hy, hz],
                [-hx, -hy, hz],
            ],
        },
        {
            normal: [0, 0, 1],
            corners: [
                [-hx, -hy, hz],
                [hx, -hy, hz],
                [hx, hy, hz],
                [-hx, hy, hz],
            ],
        },
        {
            normal: [0, 0, -1],
            corners: [
                [hx, -hy, -hz],
                [-hx, -hy, -hz],
                [-hx, hy, -hz],
                [hx, hy, -hz],
            ],
        },
    ];

    const positions: number[] = [];
    const normals: number[] = [];
    const uvs: number[] = [];
    const indices: number[] = [];

    faces.forEach((face, faceIndex) => {
        const base = faceIndex * 4;
        face.corners.forEach(corner => {
            positions.push(...corner);
            normals.push(...face.normal);
        });
        uvs.push(0, 0, 1, 0, 1, 1, 0, 1);
        indices.push(base, base + 1, base + 2, base, base + 2, base + 3);
    });

    const geometry = new BufferGeometry();
    geometry.setIndex(indices);
    geometry.setAttribute('position', new BufferAttribute(new Float32Array(positions), 3));
    geometry.setAttribute('normal', new BufferAttribute(new Float32Array(normals), 3));
    geometry.setAttribute('uv', new BufferAttribute(new Float32Array(uvs), 2));
    geometry.computeBoundingSphere();
    return geometry;
}

/** Lamp cone with apex at -Z and open mouth facing +Z so `lookAt(target)` points the beam at the target. */
function createLampConeGeometry(radius: number, height: number, segments = 32) {
    const halfHeight = height * 0.5;
    const positions: number[] = [0, 0, -halfHeight];
    const normals: number[] = [0, 0, -1];
    const indices: number[] = [];
    const slantLen = Math.hypot(height, radius) || 1;
    const radialN = height / slantLen;
    const axialN = -radius / slantLen;

    for (let i = 0; i <= segments; i++) {
        const angle = (i / segments) * Math.PI * 2;
        const cos = Math.cos(angle);
        const sin = Math.sin(angle);
        positions.push(cos * radius, sin * radius, halfHeight);
        normals.push(cos * radialN, sin * radialN, axialN);
    }

    for (let i = 1; i <= segments; i++) {
        indices.push(0, i + 1, i);
    }

    const geometry = new BufferGeometry();
    geometry.setIndex(indices);
    geometry.setAttribute('position', new BufferAttribute(new Float32Array(positions), 3));
    geometry.setAttribute('normal', new BufferAttribute(new Float32Array(normals), 3));
    geometry.computeBoundingSphere();
    return geometry;
}
