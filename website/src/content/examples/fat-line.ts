/**
 * @file Screen-space wide & dashed lines (`FatLineMaterial`).
 *
 * Demonstrates building a `FatLineBufferGeometry` from line segments, populating
 * per-segment dash distances via `InstancedBufferAttribute`, and live-tuning
 * screen-space pixel width and dual-dash patterns in Tweakpane (`+Y` up, meters).
 */
import {
    BackgroundMode,
    BufferAttribute,
    BufferGeometry,
    Color,
    FatLineBufferGeometry,
    FatLineMaterial,
    FatLineSegments,
    InstancedBufferAttribute,
    PerspectiveCamera,
    setViewerConfig,
    Vector3,
} from '@manycore/aholo-viewer';
import type { RenderRuntime } from '../../client/render-runtime.js';

export default async function runner({ renderer, control, configPanel }: RenderRuntime) {
    const { scene, viewer } = renderer;

    // 1. Configure a dark slate background to make the cyan wireframe stand out.
    setViewerConfig(viewer, {
        pipeline: {
            Background: {
                up: new Vector3(0, 1, 0),
                ground: { enabled: false },
                background: {
                    active: BackgroundMode.BasicBackground,
                    basic: { color: new Color(0x0f172a) },
                },
            },
        },
    });

    // 2. Position the +Y up camera and enable orbit controls around the origin.
    const camera = viewer.getCamera() as PerspectiveCamera;
    camera.up.set(0, 1, 0);
    camera.near = 0.1;
    camera.far = 200;
    camera.updateProjectionMatrix();
    camera.position.set(0, 3.2, 8.2);
    camera.lookAt(new Vector3(0, 0, 0));
    control.setOptions({
        enabled: true,
        useOrbit: true,
        orbitCenter: { x: 0, y: 0, z: 0 },
        moveSpeed: 4,
        panSpeed: 0.015,
        wheelSpeed: 0.015,
    });

    // 3. Build a 3m-radius icosahedron wireframe and compute cumulative segment distances for dashing.
    const edgeGeometry = createIcosahedronEdgeGeometry(3);
    const fatLineGeometry = new FatLineBufferGeometry(edgeGeometry.forceCastTopology());
    computeFatLineDistances(fatLineGeometry);

    const params = {
        color: '#68d9cd',
        opacity: 1,
        fatLineWidth: 8,
        enableDash: true,
        scale: 1,
        dashSize: 0.45,
        gapSize: 0.25,
        dashSize2: 0,
        gapSize2: 0,
    };

    const fatLineMaterial = new FatLineMaterial({
        color: params.color,
        opacity: params.opacity,
        fatLineWidth: params.fatLineWidth,
        enableDash: params.enableDash,
        scale: params.scale,
        dashSize: params.dashSize,
        gapSize: params.gapSize,
        dashSize2: params.dashSize2,
        gapSize2: params.gapSize2,
    });

    const fatLine = new FatLineSegments(fatLineGeometry, fatLineMaterial);
    scene.add(fatLine);

    // 4. Bind live material controls in the Tweakpane config panel.
    const applyParams = () => {
        fatLineMaterial.setValues({
            color: params.color,
            opacity: params.opacity,
            transparent: params.opacity < 1,
            fatLineWidth: params.fatLineWidth,
            enableDash: params.enableDash,
            scale: params.scale,
            dashSize: params.dashSize,
            gapSize: params.gapSize,
            dashSize2: params.dashSize2,
            gapSize2: params.gapSize2,
        });
        renderer.render();
    };

    const pane = configPanel.createPane({ title: 'FatLine' });
    pane.addBinding(params, 'color', { label: 'Color' }).on('change', applyParams);
    pane.addBinding(params, 'opacity', { label: 'Opacity', min: 0.05, max: 1, step: 0.01 }).on('change', applyParams);
    pane.addBinding(params, 'fatLineWidth', { label: 'Width (px)', min: 1, max: 20, step: 0.5 }).on(
        'change',
        applyParams,
    );
    pane.addBinding(params, 'enableDash', { label: 'Dashed' }).on('change', applyParams);

    const dashFolder = pane.addFolder({ title: 'Dash Pattern', expanded: true });
    dashFolder.addBinding(params, 'scale', { label: 'Scale', min: 0.2, max: 3, step: 0.05 }).on('change', applyParams);
    dashFolder
        .addBinding(params, 'dashSize', { label: 'Dash 1 (m)', min: 0.05, max: 1.5, step: 0.05 })
        .on('change', applyParams);
    dashFolder
        .addBinding(params, 'gapSize', { label: 'Gap 1 (m)', min: 0.05, max: 1, step: 0.05 })
        .on('change', applyParams);
    dashFolder
        .addBinding(params, 'dashSize2', { label: 'Dash 2 (m)', min: 0, max: 1.5, step: 0.05 })
        .on('change', applyParams);
    dashFolder
        .addBinding(params, 'gapSize2', { label: 'Gap 2 (m)', min: 0, max: 1, step: 0.05 })
        .on('change', applyParams);

    // 5. Rotate the wireframe smoothly around the vertical +Y axis.
    renderer.frame(({ time, delta }) => {
        control.update(delta);
        fatLine.rotation.y = time * 0.0002;
        return true;
    });

    renderer.render();

    // 6. Remove scene object and dispose geometry/material resources.
    return () => {
        scene.remove(fatLine);
        fatLine.destroy();
        fatLineMaterial.destroy();
        fatLineGeometry.destroy();
        edgeGeometry.destroy();
    };
}

/** Generate all 30 unique line segments of a regular icosahedron scaled to `radius` meters. */
function createIcosahedronEdgeGeometry(radius: number) {
    const phi = (1 + Math.sqrt(5)) * 0.5;
    const rawVertices: [number, number, number][] = [
        [-1, phi, 0],
        [1, phi, 0],
        [-1, -phi, 0],
        [1, -phi, 0],
        [0, -1, phi],
        [0, 1, phi],
        [0, -1, -phi],
        [0, 1, -phi],
        [phi, 0, -1],
        [phi, 0, 1],
        [-phi, 0, -1],
        [-phi, 0, 1],
    ];

    const scale = radius / Math.hypot(1, phi);
    const vertices = rawVertices.map(([x, y, z]) => [x * scale, y * scale, z * scale] as const);
    const segments: number[] = [];

    // Adjacent vertices in raw golden-ratio coordinates have squared distance 4.
    for (let i = 0; i < rawVertices.length; i++) {
        const a = rawVertices[i]!;
        for (let j = i + 1; j < rawVertices.length; j++) {
            const b = rawVertices[j]!;
            const dx = a[0] - b[0];
            const dy = a[1] - b[1];
            const dz = a[2] - b[2];
            if (dx * dx + dy * dy + dz * dz < 4.5) {
                segments.push(...vertices[i]!, ...vertices[j]!);
            }
        }
    }

    const geometry = new BufferGeometry();
    geometry.setAttribute('position', new BufferAttribute(new Float32Array(segments), 3));
    return geometry;
}

/** Populate `instanceDistanceStart` / `instanceDistanceEnd` attributes required for dashed `FatLineMaterial`. */
function computeFatLineDistances(geometry: FatLineBufferGeometry) {
    const instanceStart = geometry.instanceStart;
    const instanceEnd = geometry.instanceEnd;
    if (!instanceStart || !instanceEnd) {
        return;
    }

    const start = new Vector3();
    const end = new Vector3();
    const distanceStart = new Float32Array(instanceStart.count);
    const distanceEnd = new Float32Array(instanceStart.count);

    for (let i = 0; i < instanceStart.count; i++) {
        start.fromBufferAttribute(instanceStart, i);
        end.fromBufferAttribute(instanceEnd, i);
        distanceStart[i] = i === 0 ? 0 : distanceEnd[i - 1]!;
        distanceEnd[i] = distanceStart[i]! + start.distanceTo(end);
    }

    geometry.setAttribute('instanceDistanceStart', new InstancedBufferAttribute(distanceStart, 1));
    geometry.setAttribute('instanceDistanceEnd', new InstancedBufferAttribute(distanceEnd, 1));
}
