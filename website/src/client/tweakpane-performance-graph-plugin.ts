import {
    BladeApi,
    BladeController,
    ClassName,
    createPlugin,
    LabelController,
    parseRecord,
    ValueMap,
    type BaseBladeParams,
    type Blade,
    type BladePlugin,
    type Controller,
    type LabelPropsObject,
    type TpPluginBundle,
    type View,
    type ViewProps,
} from '@tweakpane/core';

interface PerformanceGraphBladeParams extends BaseBladeParams {
    view: 'performancegraph';
    label?: string;
    min?: number;
    max?: number;
    rows?: number;
    frameColor?: string;
    cpuColor?: string;
}

interface PerformanceSample {
    frameTime: number;
    cpuTime: number;
}

interface GuideLine {
    ms: number;
    label: string;
    line: SVGLineElement;
    text: SVGTextElement;
}

const graphClassName = ClassName('grl');
const SVG_NAMESPACE = 'http://www.w3.org/2000/svg';
const HISTORY_SIZE = 120;
const REFERENCE_BUDGETS = [
    { ms: 16.67, label: '16.6ms' },
    { ms: 33.33, label: '33.3ms' },
];

class PerformanceGraphView implements View {
    readonly element: HTMLElement;
    private readonly svgElement: SVGSVGElement;
    private readonly frameAreaElement: SVGPolygonElement;
    private readonly cpuAreaElement: SVGPolygonElement;
    private readonly frameLineElement: SVGPolylineElement;
    private readonly cpuLineElement: SVGPolylineElement;
    private readonly guideLines: GuideLine[];
    private readonly frameValueElement: HTMLSpanElement;
    private readonly cpuValueElement: HTMLSpanElement;
    private readonly scaleElement: HTMLSpanElement;
    private readonly samples: PerformanceSample[] = [];
    private min: number;
    private max: number;

    constructor(
        doc: Document,
        viewProps: ViewProps,
        config: {
            min: number;
            max: number;
            rows: number;
            frameColor: string;
            cpuColor: string;
        },
    ) {
        this.min = config.min;
        this.max = config.max;
        this.element = doc.createElement('div');
        this.element.classList.add(graphClassName(), 'aholo-perf-graph');
        viewProps.bindClassModifiers(this.element);

        const headerElement = doc.createElement('div');
        headerElement.classList.add('aholo-perf-graph_header');

        const legendElement = doc.createElement('div');
        legendElement.classList.add('aholo-perf-graph_legend');

        this.frameValueElement = this.createLegendItem(doc, legendElement, 'Frame', config.frameColor);
        this.cpuValueElement = this.createLegendItem(doc, legendElement, 'CPU', config.cpuColor);

        this.scaleElement = doc.createElement('span');
        this.scaleElement.classList.add('aholo-perf-graph_scale');
        this.scaleElement.title = 'Scroll on graph to adjust Y-axis scale';
        this.updateScaleLabel();

        headerElement.append(legendElement, this.scaleElement);
        this.element.appendChild(headerElement);

        this.svgElement = doc.createElementNS(SVG_NAMESPACE, 'svg');
        this.svgElement.classList.add(graphClassName('g'));
        this.svgElement.style.height = `calc(var(--cnt-usz) * ${config.rows})`;
        this.element.appendChild(this.svgElement);

        this.guideLines = REFERENCE_BUDGETS.map(budget => {
            const line = doc.createElementNS(SVG_NAMESPACE, 'line');
            line.classList.add('aholo-perf-graph_guide');
            const text = doc.createElementNS(SVG_NAMESPACE, 'text');
            text.classList.add('aholo-perf-graph_guide-label');
            text.setAttribute('text-anchor', 'end');
            text.textContent = budget.label;
            this.svgElement.append(line, text);
            return { ...budget, line, text };
        });

        this.frameAreaElement = this.createArea(doc, config.frameColor, '0.11');
        this.cpuAreaElement = this.createArea(doc, config.cpuColor, '0.14');
        this.frameLineElement = this.createLine(doc, config.frameColor);
        this.cpuLineElement = this.createLine(doc, config.cpuColor);
        this.svgElement.append(this.frameAreaElement, this.cpuAreaElement, this.frameLineElement, this.cpuLineElement);

        const resizeObserver = new ResizeObserver(() => this.draw());
        resizeObserver.observe(this.element);
        viewProps.handleDispose(() => resizeObserver.disconnect());
    }

    push(frameTime: number, cpuTime: number): void {
        this.samples.push({ frameTime, cpuTime });
        if (this.samples.length > HISTORY_SIZE) {
            this.samples.shift();
        }
        this.frameValueElement.textContent = `Frame ${frameTime.toFixed(1)}ms`;
        this.cpuValueElement.textContent = `CPU ${cpuTime.toFixed(1)}ms`;
        this.draw();
    }

    setRange(min: number, max: number): void {
        this.min = min;
        this.max = max;
        this.updateScaleLabel();
        this.draw();
    }

    private updateScaleLabel(): void {
        this.scaleElement.textContent = `0–${Math.round(this.max)}ms`;
    }

    private createArea(doc: Document, color: string, opacity: string): SVGPolygonElement {
        const areaElement = doc.createElementNS(SVG_NAMESPACE, 'polygon');
        areaElement.setAttribute('stroke', 'none');
        areaElement.style.fill = color;
        areaElement.style.fillOpacity = opacity;
        return areaElement;
    }

    private createLine(doc: Document, color: string): SVGPolylineElement {
        const lineElement = doc.createElementNS(SVG_NAMESPACE, 'polyline');
        lineElement.setAttribute('fill', 'none');
        lineElement.setAttribute('stroke-linecap', 'round');
        lineElement.setAttribute('stroke-linejoin', 'round');
        lineElement.setAttribute('stroke-width', '1.75');
        lineElement.setAttribute('vector-effect', 'non-scaling-stroke');
        lineElement.style.stroke = color;
        return lineElement;
    }

    private createLegendItem(doc: Document, parent: HTMLDivElement, label: string, color: string): HTMLSpanElement {
        const itemElement = doc.createElement('span');
        itemElement.classList.add('aholo-perf-graph_item');

        const dotElement = doc.createElement('span');
        dotElement.classList.add('aholo-perf-graph_dot');
        dotElement.style.backgroundColor = color;

        const textElement = doc.createElement('span');
        textElement.textContent = `${label} --`;

        itemElement.append(dotElement, textElement);
        parent.appendChild(itemElement);
        return textElement;
    }

    private draw(): void {
        const width = this.svgElement.clientWidth;
        const height = this.svgElement.clientHeight;
        if (width === 0 || height === 0) {
            return;
        }

        const range = Math.max(this.max - this.min, Number.EPSILON);
        const toY = (val: number) => {
            const clamped = Math.min(Math.max(val, this.min), this.max);
            return height - ((clamped - this.min) / range) * height;
        };

        for (const guide of this.guideLines) {
            const visible = guide.ms > this.min && guide.ms < this.max * 0.94;
            guide.line.style.display = visible ? '' : 'none';
            guide.text.style.display = visible ? '' : 'none';
            if (visible) {
                const y = toY(guide.ms);
                guide.line.setAttribute('x1', '0');
                guide.line.setAttribute('x2', String(width));
                guide.line.setAttribute('y1', String(y));
                guide.line.setAttribute('y2', String(y));
                guide.text.setAttribute('x', String(width - 4));
                guide.text.setAttribute('y', String(Math.max(10, y - 2)));
            }
        }

        if (this.samples.length === 0) {
            return;
        }

        const step = width / (HISTORY_SIZE - 1);
        const startX = width - step * (this.samples.length - 1);
        const endX = startX + (this.samples.length - 1) * step;

        const buildPoints = (key: keyof PerformanceSample) =>
            this.samples
                .map((sample, index) => {
                    const x = startX + index * step;
                    const y = toY(sample[key]);
                    return `${x},${y}`;
                })
                .join(' ');

        const framePoints = buildPoints('frameTime');
        const cpuPoints = buildPoints('cpuTime');
        this.frameLineElement.setAttribute('points', framePoints);
        this.cpuLineElement.setAttribute('points', cpuPoints);

        if (this.samples.length >= 2) {
            this.frameAreaElement.setAttribute('points', `${startX},${height} ${framePoints} ${endX},${height}`);
            this.cpuAreaElement.setAttribute('points', `${startX},${height} ${cpuPoints} ${endX},${height}`);
        } else {
            this.frameAreaElement.removeAttribute('points');
            this.cpuAreaElement.removeAttribute('points');
        }
    }
}

class PerformanceGraphController implements Controller<PerformanceGraphView> {
    readonly view: PerformanceGraphView;
    readonly viewProps: ViewProps;
    private min: number;
    private max: number;

    constructor(
        doc: Document,
        viewProps: ViewProps,
        config: {
            min: number;
            max: number;
            rows: number;
            frameColor: string;
            cpuColor: string;
        },
    ) {
        this.viewProps = viewProps;
        this.min = config.min;
        this.max = config.max;
        this.view = new PerformanceGraphView(doc, viewProps, config);
    }

    get maxValue(): number {
        return this.max;
    }

    set maxValue(max: number) {
        this.max = max;
        this.view.setRange(this.min, this.max);
    }

    push(frameTime: number, cpuTime: number): void {
        this.view.push(frameTime, cpuTime);
    }
}

class PerformanceGraphBladeController extends BladeController {
    readonly graphController: PerformanceGraphController;

    constructor(
        doc: Document,
        config: {
            blade: Blade;
            label?: string;
            min: number;
            max: number;
            rows: number;
            frameColor: string;
            cpuColor: string;
            viewProps: ViewProps;
        },
    ) {
        const graphController = new PerformanceGraphController(doc, config.viewProps, config);
        const labelController = new LabelController(doc, {
            blade: config.blade,
            props: ValueMap.fromObject<LabelPropsObject>({ label: config.label }),
            valueController: graphController,
        });
        super({
            blade: config.blade,
            view: labelController.view,
            viewProps: config.viewProps,
        });
        this.graphController = graphController;
    }
}

export class PerformanceGraphBladeApi extends BladeApi<PerformanceGraphBladeController> {
    get max(): number {
        return this.controller.graphController.maxValue;
    }

    set max(max: number) {
        this.controller.graphController.maxValue = max;
    }

    push(frameTime: number, cpuTime: number): void {
        this.controller.graphController.push(frameTime, cpuTime);
    }
}

const PerformanceGraphBladePlugin: BladePlugin<PerformanceGraphBladeParams> = createPlugin({
    id: 'aholo-performance-graph',
    type: 'blade',
    accept(params) {
        const result = parseRecord<PerformanceGraphBladeParams>(params, p => ({
            view: p.required.constant('performancegraph'),
            label: p.optional.string,
            min: p.optional.number,
            max: p.optional.number,
            rows: p.optional.number,
            frameColor: p.optional.string,
            cpuColor: p.optional.string,
        }));
        return result ? { params: result } : null;
    },
    controller(args) {
        return new PerformanceGraphBladeController(args.document, {
            blade: args.blade,
            label: args.params.label,
            min: args.params.min ?? 0,
            max: args.params.max ?? 100,
            rows: args.params.rows ?? 3,
            frameColor: args.params.frameColor ?? '#f59e0b',
            cpuColor: args.params.cpuColor ?? '#0385ff',
            viewProps: args.viewProps,
        });
    },
    api(args) {
        return args.controller instanceof PerformanceGraphBladeController
            ? new PerformanceGraphBladeApi(args.controller)
            : null;
    },
});

export const PerformanceGraphPlugin: TpPluginBundle = {
    id: 'aholo-performance-graph',
    plugin: PerformanceGraphBladePlugin,
};
