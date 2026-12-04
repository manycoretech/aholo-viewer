import {
    BackgroundMode,
    Color,
    SplatLoader,
    SplatUtils,
    ToneMapping,
    setViewerConfig,
    type Viewer,
} from '@manycore/aholo-viewer';
import type { ViewerLabels } from './viewer-labels.js';

const { SplatPackType } = SplatLoader;
const VIEWER_SETTINGS_VERSION = 'v1';

type SplatPackTypeValue = (typeof SplatPackType)[keyof typeof SplatPackType];
type ToneMappingValue = (typeof ToneMapping)[keyof typeof ToneMapping];
type SplattingPresetId =
    | 'custom'
    | 'maxQuality'
    | 'qualityFirst'
    | 'balanced'
    | 'performanceFirst'
    | 'extremePerformance';

export interface ViewerParams {
    splattingPreset: SplattingPresetId;
    pixelRatio: number;
    splatPackType: SplatPackTypeValue;
    maxSh: number;
    maxStdDev: number;
    packHighPrecisionEnabled: boolean;
    precalculateEnabled: boolean;
    repackEnabled: boolean;
    radial: boolean;
    cameraRelativeEnabled: boolean;
    renderAttachHighPrecisionEnabled: boolean;
    detailCullingAlphaEnabled: boolean;
    preBlurAmount: number;
    blurAmount: number;
    focalAdjustment: number;
    detailCullingThreshold: number;
    maxPixelRadius: number;
    minIntervalMs: number;
    sortSplatDistance: number;
    sortSplatCoorient: number;
    sortCameraDistance: number;
    sortCameraCoorient: number;
    compositeEnabled: boolean;
    toneMapping: ToneMappingValue;
    exposure: number;
    highlightEnabled: boolean;
    highlightSize: number;
    highlightColor: string;
    lodMinLevel: number;
    lodMovingMinLevel: number;
    lodMaxBudget: number;
    lodPixelLimitEnabled: boolean;
    lodFrustumCullingEnabled: boolean;
    lodHysteresisTicks: number;
    lodSchedulerParallelCounts: number;
    lodSchedulerExistingTaskLimit: number;
    lodSchedulerMinDuration: number;
}

const VIEWER_SHARED_DEFAULTS = {
    pixelRatio: 1,
    repackEnabled: true,
    preBlurAmount: 0.3,
    blurAmount: 0,
    focalAdjustment: 2,
    maxPixelRadius: 1024,
    radial: false,
    sortSplatDistance: 0.1,
    sortSplatCoorient: 0.99999,
    sortCameraDistance: 1,
    sortCameraCoorient: 0.99,
    toneMapping: ToneMapping.Linear,
    exposure: 1,
    highlightEnabled: false,
    highlightSize: 2,
    highlightColor: '#0000ff',
    lodMinLevel: 0,
    lodMovingMinLevel: 2,
    lodMaxBudget: 6_000_000,
    lodPixelLimitEnabled: true,
    lodFrustumCullingEnabled: true,
    lodHysteresisTicks: 4,
    lodSchedulerParallelCounts: 8,
    lodSchedulerExistingTaskLimit: 64,
    lodSchedulerMinDuration: 160,
} satisfies Partial<ViewerParams>;

type SplattingPresetParams = Omit<ViewerParams, keyof typeof VIEWER_SHARED_DEFAULTS | 'splattingPreset'>;

const VIEWER_SPLATTING_PRESETS: Record<Exclude<SplattingPresetId, 'custom'>, SplattingPresetParams> = {
    maxQuality: {
        splatPackType: SplatPackType.Compressed,
        maxSh: 3,
        maxStdDev: 8,
        packHighPrecisionEnabled: true,
        precalculateEnabled: true,
        cameraRelativeEnabled: false,
        compositeEnabled: true,
        renderAttachHighPrecisionEnabled: true,
        detailCullingAlphaEnabled: false,
        detailCullingThreshold: 1,
        minIntervalMs: 0,
    },
    qualityFirst: {
        splatPackType: SplatPackType.Compressed,
        maxSh: 3,
        maxStdDev: 8,
        packHighPrecisionEnabled: true,
        precalculateEnabled: true,
        cameraRelativeEnabled: false,
        compositeEnabled: false,
        renderAttachHighPrecisionEnabled: false,
        detailCullingAlphaEnabled: false,
        detailCullingThreshold: 1,
        minIntervalMs: 0,
    },
    balanced: {
        splatPackType: SplatPackType.SuperCompressed,
        maxSh: 3,
        maxStdDev: 8,
        packHighPrecisionEnabled: false,
        precalculateEnabled: true,
        cameraRelativeEnabled: true,
        compositeEnabled: false,
        renderAttachHighPrecisionEnabled: false,
        detailCullingAlphaEnabled: false,
        detailCullingThreshold: 1,
        minIntervalMs: 0,
    },
    performanceFirst: {
        splatPackType: SplatPackType.SuperCompressed,
        maxSh: 3,
        maxStdDev: 5,
        packHighPrecisionEnabled: false,
        precalculateEnabled: true,
        cameraRelativeEnabled: false,
        compositeEnabled: false,
        renderAttachHighPrecisionEnabled: false,
        detailCullingAlphaEnabled: true,
        detailCullingThreshold: 1,
        minIntervalMs: 0,
    },
    extremePerformance: {
        splatPackType: SplatPackType.SuperCompressed,
        maxSh: 0,
        maxStdDev: 5,
        packHighPrecisionEnabled: false,
        precalculateEnabled: false,
        cameraRelativeEnabled: false,
        compositeEnabled: false,
        renderAttachHighPrecisionEnabled: false,
        detailCullingAlphaEnabled: true,
        detailCullingThreshold: 4,
        minIntervalMs: 160,
    },
};

export function createDefaultParams(): ViewerParams {
    return {
        ...VIEWER_SHARED_DEFAULTS,
        ...VIEWER_SPLATTING_PRESETS.qualityFirst,
        splattingPreset: 'qualityFirst',
    };
}

function applySplattingPreset(params: ViewerParams, preset: SplattingPresetId, keepPrecalculateDisabled: boolean) {
    if (preset !== 'custom') {
        Object.assign(params, VIEWER_SPLATTING_PRESETS[preset]);
    }
    params.splattingPreset = preset;

    if (keepPrecalculateDisabled) {
        params.precalculateEnabled = false;
    }
}

const SECTION_ICONS = {
    pack: '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M8 1.75 13.5 4.8v6.4L8 14.25 2.5 11.2V4.8L8 1.75Zm0 6.25 5.5-3.2M8 8v6.25M8 8 2.5 4.8"/></svg>',
    raster: '<svg viewBox="0 0 16 16" aria-hidden="true"><rect x="2" y="2" width="4.5" height="4.5" rx="1"/><rect x="9.5" y="2" width="4.5" height="4.5" rx="1"/><rect x="2" y="9.5" width="4.5" height="4.5" rx="1"/><circle cx="11.75" cy="11.75" r="2.25"/></svg>',
    sort: '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M5 3v10m0 0-2.25-2.25M5 13l2.25-2.25M11 13V3m0 0L8.75 5.25M11 3l2.25 2.25"/></svg>',
    composite:
        '<svg viewBox="0 0 16 16" aria-hidden="true"><circle cx="8" cy="8" r="5.5"/><path d="M8 2.5v11M8 5.25l3.75 2.25M8 8.25l4 2.25"/></svg>',
    highlight:
        '<svg viewBox="0 0 16 16" aria-hidden="true"><circle cx="8" cy="8" r="2.25"/><path d="M8 2v2M8 12v2M2 8h2M12 8h2"/></svg>',
    lod: '<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M8 2.25 13.75 5.5 8 8.75 2.25 5.5 8 2.25Zm-5.75 6L8 11.5l5.75-3.25m-11.5 2.75L8 14.25 13.75 11"/></svg>',
    chevron: '<svg class="vcfg-chevron" viewBox="0 0 16 16" aria-hidden="true"><path d="m6 4 4 4-4 4"/></svg>',
    selectChevron:
        '<svg class="vcfg-select-chevron" viewBox="0 0 16 16" aria-hidden="true"><path d="m4.5 6.25 3.5 3.5 3.5-3.5"/></svg>',
    info: '<svg viewBox="0 0 16 16" aria-hidden="true"><circle cx="8" cy="8" r="6"/><path d="M8 7.25v3.5M8 5.25h.01"/></svg>',
} as const;

const PACK_TYPE_SHORT_LABELS: Record<SplatPackTypeValue, string> = {
    [SplatPackType.Raw]: 'Raw',
    [SplatPackType.Compressed]: 'Compressed',
    [SplatPackType.SuperCompressed]: 'Super',
    [SplatPackType.Sog]: 'SOG',
};

const TONE_MAPPING_OPTIONS: Array<{ label: string; value: ToneMappingValue }> = [
    { label: 'Linear', value: ToneMapping.Linear },
    { label: 'Reinhard', value: ToneMapping.Reinhard },
    { label: 'ACES', value: ToneMapping.ACES },
    { label: 'ACESFilmic', value: ToneMapping.ACESFilmic },
    { label: 'Neutral', value: ToneMapping.Neutral },
];

const TONE_MAPPING_LABELS = new Map(TONE_MAPPING_OPTIONS.map(option => [option.value, option.label]));

type NumericParamKey = Exclude<
    {
        [K in keyof ViewerParams]: ViewerParams[K] extends number ? K : never;
    }[keyof ViewerParams],
    'splatPackType' | 'toneMapping'
>;

type BooleanParamKey = {
    [K in keyof ViewerParams]: ViewerParams[K] extends boolean ? K : never;
}[keyof ViewerParams];

function el<K extends keyof HTMLElementTagNameMap>(
    tag: K,
    className?: string,
    textContent?: string,
): HTMLElementTagNameMap[K] {
    const node = document.createElement(tag);
    if (className) {
        node.className = className;
    }
    if (textContent !== undefined) {
        node.textContent = textContent;
    }
    return node;
}

const SVG_NS = 'http://www.w3.org/2000/svg';

function getDecimalDigits(step: number) {
    const text = step.toString();
    const expMatch = text.match(/e-(\d+)$/i);
    if (expMatch) {
        return Number(expMatch[1]);
    }
    const dotIndex = text.indexOf('.');
    return dotIndex === -1 ? 0 : text.length - dotIndex - 1;
}

function clampToRange(value: number, min: number, max: number, decimals: number) {
    const rounded = Number(value.toFixed(decimals));
    return Math.min(max, Math.max(min, rounded));
}

function snapToStep(value: number, min: number, max: number, step: number) {
    const decimals = getDecimalDigits(step);
    const snapped = Number((Math.round(value / step) * step).toFixed(decimals));
    return Math.min(max, Math.max(min, snapped));
}

function computePointerScale(min: number, max: number, step: number) {
    const span = max - min;
    if (!Number.isFinite(span) || span <= 0) {
        return step / 10;
    }
    const steps = span / step;
    if (steps <= 15) {
        return step / 12;
    }
    if (steps <= 60) {
        return step / 8;
    }
    if (steps <= 200) {
        return step / 4;
    }
    return step / 2;
}

function formatNumberInput(value: number, step: number, format?: (value: number) => string) {
    if (format) {
        return format(value);
    }
    const decimals = getDecimalDigits(step);
    if (decimals === 0) {
        return String(Math.round(value));
    }
    return value.toFixed(decimals);
}

function formatBudgetShort(value: number) {
    const millions = value / 1_000_000;
    return `${Number.isInteger(millions) ? millions : millions.toFixed(1)}M`;
}

export function setupConfigPanel(
    container: HTMLElement,
    labels: ViewerLabels,
    params: ViewerParams,
    shouldKeepPrecalculateDisabled: () => boolean,
    onChange: () => void,
) {
    const lifetime = new AbortController();
    const { signal } = lifetime;
    const syncers: Array<() => void> = [];
    let isApplyingPreset = false;

    const root = el('div', 'vcfg-root');
    const tooltipHost = container.closest<HTMLElement>('.viewer-shell') ?? document.body;
    const dragTooltip = el('div', 'vcfg-drag-tooltip');
    dragTooltip.hidden = true;
    dragTooltip.setAttribute('aria-hidden', 'true');
    tooltipHost.append(dragTooltip);
    let endActiveDrag: (() => void) | undefined;

    const showDragTooltip = (text: string, tipScreenX: number, fieldRect: DOMRect) => {
        dragTooltip.textContent = text;
        dragTooltip.hidden = false;
        const halfWidth = dragTooltip.offsetWidth / 2;
        const height = dragTooltip.offsetHeight;
        const clampedX = Math.min(window.innerWidth - halfWidth - 8, Math.max(halfWidth + 8, tipScreenX));
        const maxArrowOffset = Math.max(0, halfWidth - 7);
        const arrowOffset = Math.min(maxArrowOffset, Math.max(-maxArrowOffset, tipScreenX - clampedX));
        const placeBelow = fieldRect.top < height + 14;
        const top = placeBelow ? fieldRect.bottom + 7 : fieldRect.top - 7;
        dragTooltip.dataset.placement = placeBelow ? 'bottom' : 'top';
        dragTooltip.style.left = `${clampedX}px`;
        dragTooltip.style.top = `${top}px`;
        dragTooltip.style.setProperty('--vcfg-tt-arrow', `calc(50% + ${arrowOffset}px)`);
    };

    const hideDragTooltip = () => {
        dragTooltip.hidden = true;
    };

    const notifyChange = (key: Exclude<keyof ViewerParams, 'splattingPreset'>) => {
        if (
            !isApplyingPreset &&
            params.splattingPreset !== 'custom' &&
            Object.hasOwn(VIEWER_SPLATTING_PRESETS.qualityFirst, key)
        ) {
            params.splattingPreset = 'custom';
        }
        syncAll();
        onChange();
    };

    const syncAll = () => {
        for (const sync of syncers) {
            sync();
        }
    };

    const refreshProgrammatic = () => {
        isApplyingPreset = true;
        syncAll();
        queueMicrotask(() => {
            isApplyingPreset = false;
        });
    };

    // --- Helper builders ---

    const createLabelWithTip = (text: string, tip?: string) => {
        const wrap = el('span', 'vcfg-label');
        const textNode = el('span', 'vcfg-label-text', text);
        textNode.title = tip ?? text;
        wrap.append(textNode);
        if (tip) {
            const tipBadge = el('span', 'vcfg-tip');
            tipBadge.title = tip;
            tipBadge.innerHTML = SECTION_ICONS.info;
            wrap.append(tipBadge);
        }
        return wrap;
    };

    const createNumberField = (options: {
        key: NumericParamKey;
        label: string;
        min: number;
        max: number;
        step: number;
        precision?: number;
        pointerScale?: number;
        unit?: string;
        tip?: string;
        format?: (value: number) => string;
    }) => {
        const inputDecimals = Math.max(getDecimalDigits(options.step), options.precision ?? 0);
        const row = el('div', 'vcfg-number-row');
        row.title = options.tip ?? options.label;
        row.append(createLabelWithTip(options.label, options.tip));

        const field = el('div', 'vcfg-number-field');

        const knob = el('div', 'vcfg-number-knob');
        knob.setAttribute('aria-hidden', 'true');

        const guide = document.createElementNS(SVG_NS, 'svg');
        guide.setAttribute('class', 'vcfg-number-guide');
        guide.setAttribute('aria-hidden', 'true');
        const guideTrack = document.createElementNS(SVG_NS, 'path');
        guideTrack.setAttribute('class', 'vcfg-number-guide-track');
        guide.append(guideTrack);
        const thumb = el('span', 'vcfg-number-thumb');
        thumb.setAttribute('aria-hidden', 'true');
        knob.append(guide, thumb);

        const numInput = el('input', 'vcfg-number-input');
        numInput.type = 'text';
        numInput.inputMode = inputDecimals > 0 ? 'decimal' : 'numeric';
        numInput.autocomplete = 'off';
        numInput.spellcheck = false;
        numInput.setAttribute('role', 'spinbutton');
        numInput.setAttribute('aria-label', options.label);
        numInput.setAttribute('aria-valuemin', String(options.min));
        numInput.setAttribute('aria-valuemax', String(options.max));

        field.append(knob, numInput);
        if (options.unit) {
            field.append(el('span', 'vcfg-unit', options.unit));
        }

        const basePointerScale = options.pointerScale ?? computePointerScale(options.min, options.max, options.step);

        const formatDisplay = (value: number) => formatNumberInput(value, options.step, options.format);
        const formatTooltip = (value: number) => {
            const text = formatDisplay(value);
            return options.unit ? `${text}${options.unit}` : text;
        };

        const commitValue = (nextValue: number, forceInputSync = false) => {
            if (!Number.isFinite(nextValue)) {
                sync(forceInputSync);
                return;
            }
            if (nextValue === params[options.key]) {
                sync(forceInputSync);
                return;
            }
            params[options.key] = nextValue;
            notifyChange(options.key);
            if (forceInputSync) {
                numInput.value = formatDisplay(params[options.key]);
            }
        };

        const parseInputText = (text: string) => {
            const trimmed = text.trim();
            if (!trimmed) {
                return Number.NaN;
            }
            return Number(trimmed);
        };

        const commitTextInput = () => {
            const raw = parseInputText(numInput.value);
            if (!Number.isFinite(raw)) {
                sync(true);
                return;
            }
            commitValue(clampToRange(raw, options.min, options.max, inputDecimals), true);
        };

        let isDragging = false;
        let activePointerId = -1;
        let originValue = 0;
        let lastClientX = 0;
        let accumulatedDelta = 0;

        const updateDragVisuals = (value: number) => {
            const knobRect = knob.getBoundingClientRect();
            const fieldRect = field.getBoundingClientRect();
            const rowRect = row.getBoundingClientRect();
            const originScreenX = knobRect.left + knobRect.width / 2;
            const rawGuideX = (value - originValue) / basePointerScale;
            const minGuideX = rowRect.left + 4 - originScreenX;
            const maxGuideX = fieldRect.right - 6 - originScreenX;
            const x = Math.min(maxGuideX, Math.max(minGuideX, rawGuideX));

            if (Math.abs(x) < 0.5) {
                guideTrack.setAttribute('d', '');
            } else {
                guideTrack.setAttribute('d', `M 0,5 L ${x},5`);
            }
            thumb.style.setProperty('--vcfg-drag-x', `${x}px`);

            showDragTooltip(formatTooltip(value), originScreenX + x, fieldRect);
        };

        const stopDrag = () => {
            if (!isDragging) {
                return;
            }
            isDragging = false;
            if (activePointerId !== -1 && knob.hasPointerCapture(activePointerId)) {
                knob.releasePointerCapture(activePointerId);
            }
            activePointerId = -1;
            delete field.dataset.dragging;
            delete row.dataset.dragging;
            delete document.documentElement.dataset.vcfgDragging;
            guideTrack.setAttribute('d', '');
            thumb.style.removeProperty('--vcfg-drag-x');
            hideDragTooltip();
            if (endActiveDrag === stopDrag) {
                endActiveDrag = undefined;
            }
            sync(true);
        };

        knob.addEventListener(
            'pointerdown',
            event => {
                if (event.button !== 0) {
                    return;
                }
                event.preventDefault();
                if (document.activeElement === numInput) {
                    commitTextInput();
                    numInput.blur();
                }
                endActiveDrag?.();
                isDragging = true;
                activePointerId = event.pointerId;
                originValue = params[options.key];
                lastClientX = event.clientX;
                accumulatedDelta = 0;
                field.dataset.dragging = 'true';
                row.dataset.dragging = 'true';
                document.documentElement.dataset.vcfgDragging = 'true';
                endActiveDrag = stopDrag;
                knob.setPointerCapture(event.pointerId);
                updateDragVisuals(originValue);
            },
            { signal },
        );

        knob.addEventListener(
            'pointermove',
            event => {
                if (!isDragging || event.pointerId !== activePointerId) {
                    return;
                }
                const dx = event.clientX - lastClientX;
                lastClientX = event.clientX;
                const multiplier = (event.shiftKey ? 10 : 1) * (event.altKey ? 0.1 : 1);
                accumulatedDelta = Math.min(
                    options.max - originValue,
                    Math.max(options.min - originValue, accumulatedDelta + dx * basePointerScale * multiplier),
                );
                const next = snapToStep(originValue + accumulatedDelta, options.min, options.max, options.step);
                commitValue(next, true);
                updateDragVisuals(params[options.key]);
            },
            { signal },
        );

        knob.addEventListener(
            'pointerup',
            event => {
                if (event.pointerId === activePointerId) {
                    stopDrag();
                }
            },
            { signal },
        );

        knob.addEventListener(
            'pointercancel',
            event => {
                if (event.pointerId === activePointerId) {
                    stopDrag();
                }
            },
            { signal },
        );

        knob.addEventListener(
            'lostpointercapture',
            () => {
                stopDrag();
            },
            { signal },
        );

        numInput.addEventListener(
            'keydown',
            event => {
                if (event.key === 'Enter') {
                    event.preventDefault();
                    commitTextInput();
                    return;
                }
                if (event.key === 'Escape') {
                    event.preventDefault();
                    sync(true);
                    numInput.blur();
                    return;
                }
                if (event.key !== 'ArrowUp' && event.key !== 'ArrowDown') {
                    return;
                }
                event.preventDefault();
                const direction = event.key === 'ArrowUp' ? 1 : -1;
                const parsed = parseInputText(numInput.value);
                const base = Number.isFinite(parsed) ? parsed : params[options.key];
                const stepScale = (event.shiftKey ? 10 : 1) * (event.altKey ? 0.1 : 1);
                const minUnit = 10 ** -inputDecimals;
                const rawStep = Math.max(minUnit, options.step * stepScale);
                const next = event.altKey
                    ? clampToRange(base + direction * rawStep, options.min, options.max, inputDecimals)
                    : snapToStep(base + direction * rawStep, options.min, options.max, options.step);
                commitValue(next, true);
            },
            { signal },
        );

        numInput.addEventListener(
            'change',
            () => {
                commitTextInput();
            },
            { signal },
        );

        numInput.addEventListener(
            'blur',
            () => {
                commitTextInput();
            },
            { signal },
        );

        const sync = (force = false) => {
            const value = params[options.key];
            numInput.setAttribute('aria-valuenow', String(value));
            if (force || document.activeElement !== numInput) {
                numInput.value = formatDisplay(value);
            }
        };

        syncers.push(() => sync());
        row.append(field);
        return row;
    };

    const createSwitchField = (options: { key: BooleanParamKey; label: string; tip?: string }) => {
        const row = el('label', 'vcfg-switch-row');
        if (options.tip) {
            row.title = options.tip;
        }
        row.append(createLabelWithTip(options.label, options.tip));

        const input = el('input', 'vcfg-switch');
        input.type = 'checkbox';
        input.setAttribute('role', 'switch');
        input.setAttribute('aria-label', options.label);

        input.addEventListener(
            'change',
            () => {
                params[options.key] = input.checked;
                notifyChange(options.key);
            },
            { signal },
        );

        syncers.push(() => {
            input.checked = params[options.key];
        });

        row.append(input);
        return row;
    };

    const createSegmentedField = <K extends Exclude<keyof ViewerParams, 'splattingPreset'>>(options: {
        key: K;
        label: string;
        tip?: string;
        choices: Array<{ label: string; value: ViewerParams[K] }>;
    }) => {
        const field = el('div', 'vcfg-field vcfg-segmented-field');
        if (options.tip) {
            field.title = options.tip;
        }
        const header = el('div', 'vcfg-field-header');
        header.append(createLabelWithTip(options.label, options.tip));

        const group = el('div', 'vcfg-segmented');
        group.setAttribute('role', 'group');
        group.setAttribute('aria-label', options.label);
        group.style.setProperty('--vcfg-cols', String(options.choices.length));

        const buttons = options.choices.map(choice => {
            const btn = el('button', 'vcfg-segmented-btn', choice.label);
            btn.type = 'button';
            btn.addEventListener(
                'click',
                () => {
                    if (params[options.key] === choice.value) {
                        return;
                    }
                    params[options.key] = choice.value;
                    notifyChange(options.key);
                },
                { signal },
            );
            group.append(btn);
            return { btn, value: choice.value };
        });

        syncers.push(() => {
            const current = params[options.key];
            for (const item of buttons) {
                item.btn.setAttribute('aria-pressed', String(item.value === current));
            }
        });

        field.append(header, group);
        return field;
    };

    const createSelectField = <K extends Exclude<keyof ViewerParams, 'splattingPreset'>>(options: {
        key: K;
        label: string;
        tip?: string;
        choices: Array<{ label: string; value: ViewerParams[K] }>;
        parse: (raw: string) => ViewerParams[K];
    }) => {
        const row = el('label', 'vcfg-inline-row');
        if (options.tip) {
            row.title = options.tip;
        }
        row.append(createLabelWithTip(options.label, options.tip));

        const selectWrap = el('span', 'vcfg-select-wrap');
        const select = el('select', 'vcfg-select');
        for (const choice of options.choices) {
            const opt = el('option', undefined, choice.label);
            opt.value = String(choice.value);
            select.append(opt);
        }
        selectWrap.append(select);
        selectWrap.insertAdjacentHTML('beforeend', SECTION_ICONS.selectChevron);

        select.addEventListener(
            'change',
            () => {
                params[options.key] = options.parse(select.value);
                notifyChange(options.key);
            },
            { signal },
        );

        syncers.push(() => {
            select.value = String(params[options.key]);
        });

        row.append(selectWrap);
        return row;
    };

    const createColorField = (options: { key: 'highlightColor'; label: string }) => {
        const row = el('div', 'vcfg-inline-row');
        row.append(createLabelWithTip(options.label));

        const controls = el('div', 'vcfg-color-controls');
        const swatchWrap = el('label', 'vcfg-color-swatch');
        const picker = el('input');
        picker.type = 'color';
        picker.setAttribute('aria-label', options.label);
        swatchWrap.append(picker);

        const hexInput = el('input', 'vcfg-hex-input');
        hexInput.type = 'text';
        hexInput.maxLength = 7;
        hexInput.spellcheck = false;
        hexInput.setAttribute('aria-label', `${options.label} hex`);

        const commitHex = (raw: string) => {
            const normalized = raw.trim().startsWith('#') ? raw.trim() : `#${raw.trim()}`;
            if (!/^#[\da-f]{6}$/iu.test(normalized)) {
                sync();
                return;
            }
            const lower = normalized.toLowerCase();
            if (params[options.key] === lower) {
                sync();
                return;
            }
            params[options.key] = lower;
            notifyChange(options.key);
        };

        picker.addEventListener(
            'input',
            () => {
                commitHex(picker.value);
            },
            { signal },
        );

        hexInput.addEventListener(
            'change',
            () => {
                commitHex(hexInput.value);
            },
            { signal },
        );

        const sync = () => {
            const color = params[options.key];
            picker.value = color;
            swatchWrap.style.setProperty('--vcfg-swatch', color);
            if (document.activeElement !== hexInput) {
                hexInput.value = color.toUpperCase();
            }
        };

        syncers.push(sync);
        controls.append(swatchWrap, hexInput);
        row.append(controls);
        return row;
    };

    const createAccordionCard = (options: {
        title: string;
        icon: string;
        summary?: () => string;
        toggleKey?: BooleanParamKey;
        colorDotKey?: 'highlightColor';
        expanded?: boolean;
    }) => {
        const details = el('details', 'vcfg-card vcfg-group');
        if (options.expanded) {
            details.open = true;
        }

        const summaryEl = el('summary', 'vcfg-group-header');
        const titleWrap = el('span', 'vcfg-group-title');
        const iconSpan = el('span', 'vcfg-group-icon');
        iconSpan.innerHTML = options.icon;
        titleWrap.append(iconSpan, el('span', undefined, options.title));

        const meta = el('span', 'vcfg-group-meta');
        if (options.colorDotKey) {
            const colorKey = options.colorDotKey;
            const dot = el('span', 'vcfg-color-dot');
            syncers.push(() => {
                dot.style.background = params[colorKey];
                dot.dataset.active = String(options.toggleKey ? params[options.toggleKey] : true);
            });
            meta.append(dot);
        }

        if (options.summary) {
            const summaryBadge = el('span', 'vcfg-group-badge');
            const getSummary = options.summary;
            syncers.push(() => {
                const text = getSummary();
                summaryBadge.textContent = text;
                summaryBadge.hidden = !text;
            });
            meta.append(summaryBadge);
        }

        if (options.toggleKey) {
            const toggleKey = options.toggleKey;
            const toggle = el('input', 'vcfg-switch vcfg-header-switch');
            toggle.type = 'checkbox';
            toggle.setAttribute('role', 'switch');
            toggle.setAttribute('aria-label', options.title);
            toggle.addEventListener(
                'click',
                event => {
                    event.stopPropagation();
                },
                { signal },
            );
            toggle.addEventListener(
                'keyup',
                event => {
                    if (event.key === ' ' || event.key === 'Enter') {
                        event.stopPropagation();
                    }
                },
                { signal },
            );
            toggle.addEventListener(
                'change',
                () => {
                    params[toggleKey] = toggle.checked;
                    notifyChange(toggleKey);
                },
                { signal },
            );
            syncers.push(() => {
                toggle.checked = params[toggleKey];
                details.dataset.enabled = String(params[toggleKey]);
            });
            meta.append(toggle);
        }

        meta.insertAdjacentHTML('beforeend', SECTION_ICONS.chevron);
        summaryEl.append(titleWrap, meta);

        const body = el('div', 'vcfg-group-body');
        details.append(summaryEl, body);
        return { details, body };
    };

    // --- 1. Overview Card: Preset + pixelRatio ---
    const overviewCard = el('section', 'vcfg-card vcfg-overview-card');

    const presetBlock = el('div', 'vcfg-preset-block');
    const presetRow = el('label', 'vcfg-inline-row');
    presetRow.title = labels.presetPackTypeTip;
    presetRow.append(createLabelWithTip(labels.preset));

    const presetSelectWrap = el('span', 'vcfg-select-wrap');
    const presetSelect = el('select', 'vcfg-select');
    presetSelect.setAttribute('aria-label', labels.preset);

    const presetItems: Array<{ id: SplattingPresetId; label: string }> = [
        { id: 'custom', label: labels.presetCustom },
        { id: 'maxQuality', label: labels.presetMaxQuality },
        { id: 'qualityFirst', label: labels.presetQualityFirst },
        { id: 'balanced', label: labels.presetBalanced },
        { id: 'performanceFirst', label: labels.presetPerformanceFirst },
        { id: 'extremePerformance', label: labels.presetExtremePerformance },
    ];

    for (const item of presetItems) {
        const opt = el('option', undefined, item.label);
        opt.value = item.id;
        presetSelect.append(opt);
    }

    presetSelectWrap.append(presetSelect);
    presetSelectWrap.insertAdjacentHTML('beforeend', SECTION_ICONS.selectChevron);
    presetRow.append(presetSelectWrap);

    presetSelect.addEventListener(
        'change',
        () => {
            const nextPreset = presetSelect.value as SplattingPresetId;
            if (nextPreset === 'custom') {
                params.splattingPreset = 'custom';
                onChange();
                return;
            }
            applySplattingPreset(params, nextPreset, shouldKeepPrecalculateDisabled());
            refreshProgrammatic();
            onChange();
        },
        { signal },
    );

    syncers.push(() => {
        presetSelect.value = params.splattingPreset;
    });

    presetBlock.append(presetRow, el('p', 'vcfg-inline-hint', labels.presetPackTypeTip));

    overviewCard.append(presetBlock);
    overviewCard.append(el('div', 'vcfg-divider'));
    overviewCard.append(
        createNumberField({
            key: 'pixelRatio',
            label: 'pixelRatio',
            min: 0.5,
            max: Math.max(2, window.devicePixelRatio),
            step: 0.1,
            unit: '×',
        }),
    );

    root.append(overviewCard);

    // --- 2. Pipeline Accordion Cards ---
    const groupsContainer = el('div', 'vcfg-groups');

    // Import / Pack
    const pack = createAccordionCard({
        title: labels.packingSettings,
        icon: SECTION_ICONS.pack,
        summary: () => `${PACK_TYPE_SHORT_LABELS[params.splatPackType]} · SH${params.maxSh}`,
    });
    pack.body.append(
        createSegmentedField({
            key: 'splatPackType',
            label: 'packType',
            tip: labels.reimportHint,
            choices: [
                { label: 'Compressed', value: SplatPackType.Compressed },
                { label: 'Super', value: SplatPackType.SuperCompressed },
                { label: 'SOG', value: SplatPackType.Sog },
            ],
        }),
        createSegmentedField({
            key: 'maxSh',
            label: 'maxShDegree',
            tip: labels.reimportHint,
            choices: [
                { label: '0', value: 0 },
                { label: '1', value: 1 },
                { label: '2', value: 2 },
                { label: '3', value: 3 },
            ],
        }),
        el('p', 'vcfg-inline-hint', labels.reimportHint),
        el('div', 'vcfg-divider'),
        createSwitchField({ key: 'packHighPrecisionEnabled', label: 'highPrecisionEnabled' }),
        createSwitchField({ key: 'repackEnabled', label: 'repackEnabled', tip: labels.repackTip }),
        createSwitchField({ key: 'precalculateEnabled', label: 'precalculateEnabled' }),
        createSwitchField({ key: 'cameraRelativeEnabled', label: 'cameraRelativeEnabled' }),
    );
    groupsContainer.append(pack.details);

    // Raster
    const raster = createAccordionCard({
        title: labels.rasterSettings,
        icon: SECTION_ICONS.raster,
        summary: () => `σ ${params.maxStdDev} · Cull ${params.detailCullingThreshold}`,
    });
    raster.body.append(
        createNumberField({ key: 'preBlurAmount', label: 'preBlurAmount', min: 0, max: 1, step: 0.1 }),
        createNumberField({ key: 'blurAmount', label: 'blurAmount', min: 0, max: 1, step: 0.1 }),
        createNumberField({ key: 'focalAdjustment', label: 'focalAdjustment', min: 0.5, max: 2, step: 0.1 }),
        createNumberField({
            key: 'detailCullingThreshold',
            label: 'detailCullingThreshold',
            min: 0,
            max: 8,
            step: 1,
            unit: 'px',
        }),
        createSwitchField({ key: 'detailCullingAlphaEnabled', label: 'detailCullingAlphaEnabled' }),
        createNumberField({
            key: 'maxPixelRadius',
            label: 'maxPixelRadius',
            min: 1,
            max: 1024,
            step: 8,
            unit: 'px',
        }),
        createNumberField({ key: 'maxStdDev', label: 'maxStdDev', min: 5, max: 8, step: 1 }),
    );
    groupsContainer.append(raster.details);

    // Sort
    const sort = createAccordionCard({
        title: labels.sortSettings,
        icon: SECTION_ICONS.sort,
        summary: () =>
            `${params.radial ? 'Radial' : 'Depth'}${params.minIntervalMs > 0 ? ` · ${params.minIntervalMs}ms` : ''}`,
    });
    sort.body.append(
        createSwitchField({ key: 'radial', label: 'radial', tip: labels.radialTip }),
        createNumberField({ key: 'minIntervalMs', label: 'minIntervalMs', min: 0, max: 160, step: 16, unit: 'ms' }),
        createNumberField({ key: 'sortSplatDistance', label: 'sortSplatDistance', min: 0, max: 1, step: 0.01 }),
        createNumberField({
            key: 'sortSplatCoorient',
            label: 'sortSplatCoorient',
            min: 0,
            max: 1,
            step: 0.00001,
            precision: 6,
            format: value => String(Number(value.toFixed(6))),
        }),
        createNumberField({ key: 'sortCameraDistance', label: 'sortCameraDistance', min: 0, max: 1, step: 0.01 }),
        createNumberField({
            key: 'sortCameraCoorient',
            label: 'sortCameraCoorient',
            min: 0,
            max: 1,
            step: 0.001,
            precision: 6,
            pointerScale: 0.00025,
            format: value => String(Number(value.toFixed(6))),
        }),
    );
    groupsContainer.append(sort.details);

    // Composite
    const composite = createAccordionCard({
        title: labels.compositeSettings,
        icon: SECTION_ICONS.composite,
        toggleKey: 'compositeEnabled',
        summary: () => (params.compositeEnabled ? (TONE_MAPPING_LABELS.get(params.toneMapping) ?? '') : ''),
    });
    composite.body.append(
        createSwitchField({ key: 'renderAttachHighPrecisionEnabled', label: 'highPrecisionEnabled' }),
        createSelectField({
            key: 'toneMapping',
            label: 'toneMapping',
            choices: TONE_MAPPING_OPTIONS,
            parse: raw => Number(raw) as ToneMappingValue,
        }),
        createNumberField({ key: 'exposure', label: 'exposure', min: 0.1, max: 4, step: 0.1 }),
    );
    groupsContainer.append(composite.details);

    // HighlightKernel
    const highlight = createAccordionCard({
        title: labels.highlightSettings,
        icon: SECTION_ICONS.highlight,
        toggleKey: 'highlightEnabled',
        colorDotKey: 'highlightColor',
        summary: () => (params.highlightEnabled ? `${params.highlightSize}px` : ''),
    });
    highlight.body.append(
        createNumberField({ key: 'highlightSize', label: 'size', min: 1, max: 10, step: 1, unit: 'px' }),
        createColorField({ key: 'highlightColor', label: 'color' }),
    );
    groupsContainer.append(highlight.details);

    // LOD
    const lod = createAccordionCard({
        title: labels.lodSettings,
        icon: SECTION_ICONS.lod,
        summary: () => `${formatBudgetShort(params.lodMaxBudget)} · L${params.lodMinLevel}`,
    });
    lod.body.append(
        createNumberField({ key: 'lodMinLevel', label: 'minLevel', min: 0, max: 4, step: 1 }),
        createNumberField({ key: 'lodMovingMinLevel', label: 'movingMinLevel', min: 0, max: 4, step: 1 }),
        createNumberField({
            key: 'lodMaxBudget',
            label: 'maxBudget',
            min: 1_000_000,
            max: 40_000_000,
            step: 100_000,
        }),
        createSwitchField({ key: 'lodPixelLimitEnabled', label: 'pixelLimitEnabled' }),
        createSwitchField({ key: 'lodFrustumCullingEnabled', label: 'frustumCullingEnabled' }),
        createNumberField({ key: 'lodHysteresisTicks', label: 'hysteresisTicks', min: 1, max: 10, step: 1 }),
        createNumberField({
            key: 'lodSchedulerParallelCounts',
            label: 'schedulerParallelCounts',
            min: 1,
            max: 16,
            step: 1,
        }),
        createNumberField({
            key: 'lodSchedulerExistingTaskLimit',
            label: 'schedulerExistingTaskLimit',
            min: 1,
            max: 128,
            step: 1,
        }),
        createNumberField({
            key: 'lodSchedulerMinDuration',
            label: 'schedulerMinDuration',
            min: 16,
            max: 1600,
            step: 16,
            unit: 'ms',
        }),
    );
    groupsContainer.append(lod.details);

    root.append(groupsContainer);
    container.replaceChildren(root);
    syncAll();

    return {
        dispose() {
            endActiveDrag?.();
            lifetime.abort();
            dragTooltip.remove();
            root.remove();
        },
        refreshProgrammatic,
    };
}

export function applyViewerConfig(viewer: Viewer, params: ViewerParams) {
    setViewerConfig(viewer, {
        pixelRatio: params.pixelRatio / window.devicePixelRatio,
        pipeline: {
            Background: {
                background: {
                    active: BackgroundMode.BasicBackground,
                    basic: { color: new Color(0, 0, 0), alpha: 1 },
                },
                ground: { enabled: false },
            },
            Splatting: {
                enabled: true,
                pack: {
                    highPrecisionEnabled: params.packHighPrecisionEnabled,
                    repackEnabled: params.repackEnabled,
                    precalculateEnabled: params.precalculateEnabled,
                    cameraRelativeEnabled: params.cameraRelativeEnabled,
                },
                raster: {
                    detailCullingAlphaEnabled: params.detailCullingAlphaEnabled,
                    preBlurAmount: params.preBlurAmount,
                    blurAmount: params.blurAmount,
                    focalAdjustment: params.focalAdjustment,
                    detailCullingThreshold: params.detailCullingThreshold,
                    maxPixelRadius: params.maxPixelRadius,
                    maxStdDev: globalThis.Math.sqrt(params.maxStdDev),
                },
                sort: {
                    radial: params.radial,
                    minIntervalMs: params.minIntervalMs,
                    sortSplatDistance: params.sortSplatDistance,
                    sortSplatCoorient: params.sortSplatCoorient,
                    sortCameraDistance: params.sortCameraDistance,
                    sortCameraCoorient: params.sortCameraCoorient,
                },
                composite: {
                    enabled: params.compositeEnabled,
                    highPrecisionEnabled: params.renderAttachHighPrecisionEnabled,
                    toneMapping: params.toneMapping,
                    exposure: params.exposure,
                },
                highlightKernel: {
                    enabled: params.highlightEnabled,
                    size: params.highlightSize,
                    color: Number.parseInt(params.highlightColor.slice(1), 16),
                },
            },
            TAA: { enabled: false },
        },
    });
}

export function getLodConfig(params: ViewerParams): Partial<SplatUtils.LodConfig> {
    return {
        minLevel: params.lodMinLevel,
        movingMinLevel: params.lodMovingMinLevel,
        maxBudget: params.lodMaxBudget,
        pixelLimitEnabled: params.lodPixelLimitEnabled,
        frustumCullingEnabled: params.lodFrustumCullingEnabled,
        hysteresisTicks: params.lodHysteresisTicks,
        schedulerParallelCounts: params.lodSchedulerParallelCounts,
        schedulerExistingTaskLimit: params.lodSchedulerExistingTaskLimit,
        schedulerMinDuration: params.lodSchedulerMinDuration,
    };
}

const NUMBER_LIMITS: Partial<Record<keyof ViewerParams, readonly [number, number]>> = {
    pixelRatio: [0.5, 4],
    maxSh: [0, 3],
    maxStdDev: [5, 8],
    preBlurAmount: [0, 1],
    blurAmount: [0, 1],
    focalAdjustment: [0.5, 2],
    detailCullingThreshold: [0, 8],
    maxPixelRadius: [1, 1024],
    minIntervalMs: [0, 160],
    sortSplatDistance: [0, 1],
    sortSplatCoorient: [0, 1],
    sortCameraDistance: [0, 1],
    sortCameraCoorient: [0, 1],
    exposure: [0.1, 4],
    highlightSize: [1, 10],
    lodMinLevel: [0, 4],
    lodMovingMinLevel: [0, 4],
    lodMaxBudget: [1_000_000, 40_000_000],
    lodHysteresisTicks: [1, 10],
    lodSchedulerParallelCounts: [1, 16],
    lodSchedulerExistingTaskLimit: [1, 128],
    lodSchedulerMinDuration: [0, 1600],
};

export function parseSavedParams(value: unknown): ViewerParams {
    if (!value || typeof value !== 'object') {
        throw new Error('Invalid viewer settings.');
    }
    const saved = value as Record<string, unknown>;
    const params = createDefaultParams();
    for (const key of Object.keys(params) as (keyof ViewerParams)[]) {
        const item = saved[key];
        if (item === undefined) {
            continue;
        }
        if (key === 'splattingPreset' && (item === 'extremePerformance0' || item === 'extremePerformance1')) {
            params.splattingPreset = 'extremePerformance';
            continue;
        }
        if (typeof item !== typeof params[key] || (typeof item === 'number' && !Number.isFinite(item))) {
            throw new Error(`Invalid viewer setting: ${key}`);
        }
        const limits = NUMBER_LIMITS[key];
        if (limits && typeof item === 'number' && (item < limits[0] || item > limits[1])) {
            throw new Error(`Viewer setting out of range: ${key}`);
        }
        Object.assign(params, { [key]: item });
    }
    if (
        (params.splattingPreset !== 'custom' && !Object.hasOwn(VIEWER_SPLATTING_PRESETS, params.splattingPreset)) ||
        ![SplatPackType.Compressed, SplatPackType.SuperCompressed, SplatPackType.Sog].includes(params.splatPackType) ||
        !Object.values(ToneMapping).includes(params.toneMapping) ||
        !/^#[\da-f]{6}$/iu.test(params.highlightColor)
    ) {
        throw new Error('Invalid viewer settings.');
    }
    return params;
}

export function restoreViewerParams(id: string) {
    const text = localStorage.getItem(`aholo:viewer:settings:${VIEWER_SETTINGS_VERSION}:${id}`);
    const cached: { version?: unknown; params?: unknown } | null = text ? JSON.parse(text) : null;
    return cached?.version === VIEWER_SETTINGS_VERSION ? parseSavedParams(cached.params) : createDefaultParams();
}

export function saveViewerParams(id: string, params: ViewerParams) {
    localStorage.setItem(
        `aholo:viewer:settings:${VIEWER_SETTINGS_VERSION}:${id}`,
        JSON.stringify({ version: VIEWER_SETTINGS_VERSION, params }),
    );
}
