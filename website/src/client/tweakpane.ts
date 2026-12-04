import {
    CompositeConstraint,
    createNumberTextInputParamsParser,
    createNumberTextPropsObject,
    createPlugin,
    createRangeConstraint,
    createStepConstraint,
    createValue,
    DefiniteRangeConstraint,
    findConstraint,
    numberFromUnknown,
    NumberTextController,
    parseNumber,
    parseRecord,
    ValueMap,
    writePrimitive,
    type BaseInputParams,
    type Constraint,
    type InputBindingPlugin,
    type NumberTextInputParams,
    type SliderPropsObject,
    type TpPluginBundle,
} from '@tweakpane/core';
import { Pane } from 'tweakpane';

export type AholoPaneConfig = ConstructorParameters<typeof Pane>[0];

interface NumberTextPluginParams extends BaseInputParams, NumberTextInputParams {
    view?: 'numbertext';
    readonly?: false;
}

function createNumberConstraint(params: NumberTextPluginParams, initialValue: number): Constraint<number> {
    const constraints: Constraint<number>[] = [];
    const stepConstraint = createStepConstraint(params, initialValue);
    if (stepConstraint) {
        constraints.push(stepConstraint);
    }
    const rangeConstraint = createRangeConstraint(params);
    if (rangeConstraint) {
        constraints.push(rangeConstraint);
    }
    return new CompositeConstraint(constraints);
}

function computePointerScale(min: number, max: number, step: number) {
    const span = max - min;
    if (!Number.isFinite(span) || span <= 0 || !Number.isFinite(step) || step <= 0) {
        return undefined;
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

const NumberTextInputPlugin: InputBindingPlugin<number, number, NumberTextPluginParams> = createPlugin({
    id: 'aholo-number-text',
    type: 'input',
    accept(value, params) {
        if (typeof value !== 'number') {
            return null;
        }
        if (params.readonly === true || params.options !== undefined) {
            return null;
        }
        if (params.view !== undefined && params.view !== 'numbertext') {
            return null;
        }
        const result = parseRecord<NumberTextPluginParams>(params, p => ({
            ...createNumberTextInputParamsParser(p),
            readonly: p.optional.constant(false),
            view: p.optional.constant('numbertext'),
        }));
        return result
            ? {
                  initialValue: value,
                  params: result,
              }
            : null;
    },
    binding: {
        reader: () => numberFromUnknown,
        constraint: args => createNumberConstraint(args.params, args.initialValue),
        writer: () => writePrimitive,
    },
    controller(args) {
        const textPropsObj = createNumberTextPropsObject(args.params, args.value.rawValue);
        const definiteRange = args.constraint && findConstraint(args.constraint, DefiniteRangeConstraint);
        if (
            args.params.pointerScale === undefined &&
            definiteRange &&
            args.params.step !== undefined &&
            args.params.step > 0
        ) {
            const min = definiteRange.values.get('min');
            const max = definiteRange.values.get('max');
            const tunedScale = computePointerScale(min, max, args.params.step);
            if (tunedScale !== undefined) {
                textPropsObj.pointerScale = tunedScale;
            }
        }
        const sliderProps = definiteRange
            ? new ValueMap<SliderPropsObject>({
                  keyScale: createValue(textPropsObj.keyScale),
                  max: definiteRange.values.value('max'),
                  min: definiteRange.values.value('min'),
              })
            : undefined;

        return new NumberTextController(args.document, {
            parser: parseNumber,
            props: ValueMap.fromObject(textPropsObj),
            sliderProps,
            value: args.value,
            viewProps: args.viewProps,
        });
    },
});

export const NumberTextPlugin: TpPluginBundle = {
    id: 'aholo-number-text',
    plugin: NumberTextInputPlugin,
};

function enhancePaneAccessibility(root: HTMLElement) {
    for (const labelEl of root.querySelectorAll<HTMLElement>('.tp-lblv_l, .tp-fldv_t')) {
        const text = labelEl.textContent?.trim();
        if (text && !labelEl.title) {
            labelEl.title = text;
        }
    }

    for (const input of root.querySelectorAll<HTMLInputElement>('.tp-ckbv_i')) {
        if (!input.getAttribute('aria-label')) {
            const label = input.closest('.tp-lblv')?.querySelector('.tp-lblv_l')?.textContent?.trim();
            if (label) {
                input.setAttribute('aria-label', label);
            }
        }
    }
}

export class AholoPane extends Pane {
    private readonly observer: MutationObserver | undefined;

    constructor(config?: AholoPaneConfig) {
        super(config);
        config?.container?.classList.add('aholo-tweakpane');
        this.registerPlugin(NumberTextPlugin);
        enhancePaneAccessibility(this.element);

        if (typeof MutationObserver !== 'undefined') {
            this.observer = new MutationObserver(() => {
                enhancePaneAccessibility(this.element);
            });
            this.observer.observe(this.element, {
                childList: true,
                subtree: true,
            });
        }
    }

    override dispose() {
        this.observer?.disconnect();
        super.dispose();
    }
}

export function createAholoPane(config?: AholoPaneConfig) {
    return new AholoPane(config);
}
