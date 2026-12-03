import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import {
    PLY_STREAMING_MIN_BYTES,
    assertAutoChunkLogMatchesMeta,
    assertLodMetaMatchesBaseline,
    assertNormalizedLogConsistency,
    assertNormalizedLogMatchesBaseline,
    assertSplitLogMatchesMeta,
    isExpectedMissingVulkanError,
    normalizeLog,
    validateGpuListOutput,
    validateLodMeta,
    validateLodMetaRanges,
    verifyPlyRoundtrip,
} from './verify.mjs';

const E2E_DIR = path.dirname(fileURLToPath(import.meta.url));
const BASELINES_DIR = path.join(E2E_DIR, 'baselines');

function makeMeta() {
    const box = { min: [0, -1000, -1], max: [1, 1000, 1] };
    return {
        magicCode: 2500660,
        type: 'lod-splat',
        version: '1.0',
        counts: 20000,
        shDegree: 3,
        levels: 2,
        forwardBox: structuredClone(box),
        files: ['chunk_0.spz', 'chunk_1.spz'],
        permanentFiles: [1],
        tree: [0, 1].map(index => ({
            bound: structuredClone(box),
            lods: [
                { file: 0, offset: index * 10000, count: 10000 },
                { file: 1, offset: index * 50, count: 50 },
            ],
        })),
    };
}

function makeAutoLog() {
    return {
        kind: 'auto',
        read: { count: 10000, sh: 3 },
        expected: { count: 3000, percent: '30.00%', ratio: '0.3', counts: 'Infinity' },
        result: { count: 3000, percent: 100 },
        write: { file: 'sample.spz', count: 3000, sh: 3 },
    };
}

const baselineFiles = fs
    .readdirSync(BASELINES_DIR)
    .filter(file => file.endsWith('.json'))
    .sort();

test('at least one scene baseline is present', () => {
    assert.ok(baselineFiles.length > 0);
});

for (const file of baselineFiles) {
    const scene = path.basename(file, '.json');

    test(`${scene} baseline logs and metadata are internally consistent`, () => {
        const baseline = JSON.parse(fs.readFileSync(path.join(BASELINES_DIR, file), 'utf8'));
        validateLodMetaRanges(scene, baseline.lodMeta);
        assertNormalizedLogConsistency(`${scene} auto`, baseline.auto);
        assertNormalizedLogMatchesBaseline(`${scene} auto`, baseline.auto, structuredClone(baseline.auto));
        assertNormalizedLogConsistency(`${scene} auto-chunk`, baseline.autoChunk);
        assertNormalizedLogMatchesBaseline(
            `${scene} auto-chunk`,
            baseline.autoChunk,
            structuredClone(baseline.autoChunk),
        );
        assertAutoChunkLogMatchesMeta(scene, baseline.autoChunk, baseline.lodMeta);
        assertNormalizedLogConsistency(`${scene} split`, baseline.split);
        assertNormalizedLogMatchesBaseline(`${scene} split`, baseline.split, structuredClone(baseline.split));
        assertSplitLogMatchesMeta(scene, baseline.split, baseline.lodMeta);
    });

    test(`${scene} permanentFiles comparison ignores order without mutating metadata`, () => {
        const baseline = JSON.parse(fs.readFileSync(path.join(BASELINES_DIR, file), 'utf8')).lodMeta;
        const current = structuredClone(baseline);
        current.permanentFiles.reverse();
        const originalBaseline = structuredClone(baseline);
        const originalCurrent = structuredClone(current);

        assertLodMetaMatchesBaseline(scene, current, baseline);
        assertLodMetaMatchesBaseline(scene, baseline, current);
        assert.deepEqual(current, originalCurrent);
        assert.deepEqual(baseline, originalBaseline);
    });
}

test('permanentFiles comparison rejects missing, added, changed and duplicate members', () => {
    const baseline = makeMeta();
    baseline.permanentFiles = [0, 1];
    for (const permanentFiles of [[0], [0, 1, 2], [0, 2], [1, 1], [1, 0, 1]]) {
        const current = { ...baseline, permanentFiles };
        assert.throws(() => assertLodMetaMatchesBaseline('permanent files', current, baseline), /permanentFiles/);
    }
});

test('permanentFiles comparison rejects missing fields, malformed arrays and invalid indices', () => {
    const baseline = makeMeta();
    baseline.permanentFiles = [0, 1];
    for (const permanentFiles of [
        undefined,
        null,
        {},
        '0,1',
        [1, '0'],
        [1, -1],
        [1, 0.5],
        [1, Infinity],
        [1, Number.NaN],
    ]) {
        const current = { ...baseline, permanentFiles };
        assert.throws(() => assertLodMetaMatchesBaseline('permanent files', current, baseline), /permanentFiles/);
    }
    const current = structuredClone(baseline);
    delete current.permanentFiles;
    assert.throws(() => assertLodMetaMatchesBaseline('permanent files', current, baseline), /object keys/);
});

test('file lists, trees, LOD levels and coordinate arrays remain order-sensitive', () => {
    const baseline = makeMeta();
    for (const change of [
        meta => {
            meta.files.reverse();
        },
        meta => {
            meta.tree.reverse();
        },
        meta => {
            meta.tree[0].lods.reverse();
        },
        meta => {
            meta.forwardBox.min.reverse();
        },
    ]) {
        const current = structuredClone(baseline);
        change(current);
        assert.throws(() => assertLodMetaMatchesBaseline('ordered arrays', current, baseline));
    }
});

test('the reported macOS bear forwardBox difference is accepted', () => {
    const baseline = makeMeta();
    baseline.forwardBox.max[0] = 0.1592825949192047;
    const current = structuredClone(baseline);
    current.forwardBox.max[0] = 0.15927201509475708;
    assertLodMetaMatchesBaseline('bear macOS bounds', current, baseline);
});

test('coordinates at the absolute tolerance boundary pass, including near zero', () => {
    const baseline = makeMeta();
    const current = structuredClone(baseline);
    for (const box of [current.forwardBox, ...current.tree.map(block => block.bound)]) {
        box.min[0] = -0.0001;
        box.max[0] = 1.0001;
    }
    assertLodMetaMatchesBaseline('bounds', current, baseline);
});

test('large positive and negative coordinates use relative tolerance', () => {
    const baseline = makeMeta();
    const current = structuredClone(baseline);
    for (const box of [current.forwardBox, ...current.tree.map(block => block.bound)]) {
        box.min[1] = -1000.1;
        box.max[1] = 1000.1;
    }
    assertLodMetaMatchesBaseline('bounds', current, baseline);
});

test('coordinate drift beyond either tolerance fails with its JSON path', () => {
    const baseline = makeMeta();
    for (const select of [meta => meta.forwardBox, meta => meta.tree[0].bound]) {
        for (const [side, axis, value] of [
            ['min', 0, -0.00011],
            ['max', 0, 1.00011],
            ['min', 1, -1000.11],
            ['max', 1, 1000.11],
        ]) {
            const current = structuredClone(baseline);
            select(current)[side][axis] = value;
            assert.throws(
                () => assertLodMetaMatchesBaseline('bounds', current, baseline),
                /coordinate at \$\..*changed beyond tolerance/,
            );
        }
    }
});

test('coordinate tolerance rejects non-finite values and numeric strings', () => {
    const baseline = makeMeta();
    for (const value of [Number.NaN, Infinity, -Infinity, '0']) {
        const current = structuredClone(baseline);
        current.forwardBox.min[0] = value;
        assert.throws(
            () => assertLodMetaMatchesBaseline('bounds', current, baseline),
            /finite numbers|expected type number/,
        );
    }
});

test('count and nonzero offset tolerances still allow 1 percent or one point', () => {
    const baseline = makeMeta();
    const current = structuredClone(baseline);
    current.tree[0].lods[0].count = 10100;
    current.tree[1].lods[0].offset = 10100;
    current.tree[0].lods[1].count = 51;
    current.tree[1].lods[1].offset = 51;
    assertLodMetaMatchesBaseline('counts', current, baseline);
    validateLodMetaRanges('counts', current);
});

test('count and offset changes beyond tolerance fail', () => {
    const baseline = makeMeta();
    for (const change of [
        meta => {
            meta.tree[0].lods[0].count = 10101;
        },
        meta => {
            meta.tree[1].lods[0].offset = 10101;
        },
        meta => {
            meta.tree[0].lods[1].count = 52;
        },
    ]) {
        const current = structuredClone(baseline);
        change(current);
        assert.throws(() => assertLodMetaMatchesBaseline('counts', current, baseline), /beyond tolerance/);
    }
});

test('schema, file references, input counts and zero offsets remain exact', () => {
    const baseline = makeMeta();
    for (const change of [
        meta => {
            meta.version = '1.1';
        },
        meta => {
            meta.magicCode += 1;
        },
        meta => {
            meta.counts += 1;
        },
        meta => {
            meta.shDegree = 2;
        },
        meta => {
            meta.levels = 3;
        },
        meta => {
            meta.files[0] = 'wrong.spz';
        },
        meta => {
            meta.permanentFiles[0] = 0;
        },
        meta => {
            meta.tree[0].lods[0].file = 1;
        },
        meta => {
            meta.tree[0].lods[0].offset = 1;
        },
        meta => {
            meta.tree.pop();
        },
        meta => {
            meta.forwardBox.min.pop();
        },
        meta => {
            meta.forwardBox.extra = 0;
        },
    ]) {
        const current = structuredClone(baseline);
        change(current);
        assert.throws(() => assertLodMetaMatchesBaseline('structure', current, baseline));
    }
});

test('range gaps and overlaps fail even when the offset is within tolerance', () => {
    const baseline = makeMeta();
    for (const offset of [9999, 10001]) {
        const current = structuredClone(baseline);
        current.tree[1].lods[0].offset = offset;
        assertLodMetaMatchesBaseline('ranges', current, baseline);
        assert.throws(() => validateLodMetaRanges('ranges', current), /gap or overlap/);
    }
});

test('metadata validation rejects malformed and inverted boxes independently of tolerance', t => {
    const outputDir = fs.mkdtempSync(path.join(os.tmpdir(), 'splat-meta-'));
    const baseline = makeMeta();
    t.after(() => {
        fs.rmSync(outputDir, { recursive: true, force: true });
    });
    for (const file of baseline.files) {
        fs.writeFileSync(path.join(outputDir, file), 'fixture');
    }
    validateLodMeta('valid', outputDir, baseline);
    for (const select of [meta => meta.forwardBox, meta => meta.tree[0].bound]) {
        for (const change of [
            box => {
                box.min = [0, 0];
            },
            box => {
                box.max[0] = Infinity;
            },
            box => {
                box.min[0] = '0';
            },
            box => {
                box.min[0] = box.max[0] + 1e-8;
            },
        ]) {
            const current = structuredClone(baseline);
            change(select(current));
            assert.throws(() => validateLodMeta('invalid', outputDir, current), /finite coordinates|inverted bounds/);
        }
    }
});

test('auto logs accept the count tolerance boundary and reject larger changes', () => {
    const baseline = makeAutoLog();
    const current = structuredClone(baseline);
    current.result = { count: 3030, percent: 101 };
    current.write.count = 3030;
    assertNormalizedLogMatchesBaseline('auto', current, baseline);
    current.result = { count: 3031, percent: 101.03 };
    current.write.count = 3031;
    assert.throws(() => assertNormalizedLogMatchesBaseline('auto', current, baseline), /beyond tolerance/);
});

test('log count and percentage consistency remain strict', () => {
    const baseline = makeAutoLog();
    const current = structuredClone(baseline);
    current.result.percent = 100.01;
    assert.throws(() => assertNormalizedLogMatchesBaseline('auto', current, baseline), /result percent/);
    current.result.percent = 100;
    current.write.count += 1;
    assert.throws(() => assertNormalizedLogMatchesBaseline('auto', current, baseline), /result\/write count/);
});

test('chunk log totals must match metadata exactly', () => {
    const meta = makeMeta();
    const log = {
        read: { count: 20000 },
        total: { blocks: 2, chunkFiles: 2 },
        levels: [{ count: 20000 }, { count: 100 }],
    };
    assertAutoChunkLogMatchesMeta('chunk', log, meta);
    log.levels[1].count += 1;
    assert.throws(() => assertAutoChunkLogMatchesMeta('chunk', log, meta), /level 1 count/);
});

test('log normalizers handle Windows CRLF output and native paths', () => {
    const autoChunkLog = [
        '[Task:Read#0] counts: 20000, SH: 3',
        '[Task:AutoChunkLod#1] Total blocks: 2, files: 2',
        '[Task:AutoChunkLod#1] \tLevel 0(100.00%): 20000(100.00%)',
        '[Task:AutoChunkLod#1] \tLevel 1 (0.50%): 100 (0.50%)',
        '[Task:Write#2] writing bundle -> dir="C:\\temp\\out\\scene" files=3',
        '[Task:Write#2] - C:\\temp\\out\\scene\\lod-meta.json (1/3)',
        '[Task:Write#2] - C:\\temp\\out\\scene\\chunk_0.spz (2/3)',
        '[Task:Write#2] - C:\\temp\\out\\scene\\chunk_1.spz (3/3)',
        '[Task:Write#2] writing bundle done -> dir="C:\\temp\\out\\scene" files=3',
    ].join('\r\n');

    const normalized = normalizeLog(autoChunkLog, 'auto-chunk');
    assert.deepEqual(
        normalized.writes.map(entry => entry.file),
        ['lod-meta.json', 'chunk_0.spz', 'chunk_1.spz'],
    );

    const splitLog = [
        '[Task:Read#0] counts: 20000, SH: 3',
        '[Task:Split#1] block precision -> 400000',
        '[Task:Write#2] writing bundle -> dir="C:\\temp\\out\\scene-split" files=2',
        '[Task:Write#2] - C:\\temp\\out\\scene-split\\block_0.spz (1/2)',
        '[Task:Write#2] - C:\\temp\\out\\scene-split\\block_1.spz (2/2)',
        '[Task:Write#2] writing bundle done -> dir="C:\\temp\\out\\scene-split" files=2',
    ].join('\r\n');

    const normalizedSplit = normalizeLog(splitLog, 'split');
    assertNormalizedLogConsistency('split', normalizedSplit);
    assertSplitLogMatchesMeta('split', normalizedSplit, makeMeta());
    assert.throws(
        () => assertSplitLogMatchesMeta('split', { ...normalizedSplit, bundle: { files: 3 } }, makeMeta()),
        /block file count/,
    );
});

test('validateGpuListOutput validates device schema and requireDevice option', () => {
    assert.deepEqual(validateGpuListOutput('[]'), []);
    assert.throws(() => validateGpuListOutput('[]', { requireDevice: true }), /no GPU devices/);

    const valid = JSON.stringify([
        {
            index: 0,
            name: 'llvmpipe (LLVM 15.0.7, 256 bits)',
            api: 0,
            apiVersion: 4206784,
            vendorId: 65541,
            deviceId: 0,
            uuid: '00000000000000000000000000000000',
        },
    ]);
    assert.equal(validateGpuListOutput(valid, { requireDevice: true }).length, 1);

    assert.throws(() => validateGpuListOutput('not json'), /valid JSON/);
    assert.throws(() => validateGpuListOutput('{}'), /JSON array/);
});

test('isExpectedMissingVulkanError recognizes driver-absent errors without masking crashes', () => {
    assert.equal(
        isExpectedMissingVulkanError('splat-transform: vk::raii::Context::createInstance: ErrorIncompatibleDriver'),
        true,
    );
    assert.equal(isExpectedMissingVulkanError('Vulkan 1.2 or newer is required'), true);
    assert.equal(isExpectedMissingVulkanError('Segmentation fault'), false);
    assert.equal(isExpectedMissingVulkanError(''), false);
});

test('verifyPlyRoundtrip checks streaming size threshold and read counts', t => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'splat-ply-'));
    t.after(() => {
        fs.rmSync(dir, { recursive: true, force: true });
    });

    const smallFile = path.join(dir, 'small.ply');
    fs.writeFileSync(smallFile, 'tiny');
    assert.throws(
        () =>
            verifyPlyRoundtrip({
                plyPath: smallFile,
                readLog: '[Task:Read#0] counts: 100, SH: 3\n',
                expectedCount: 100,
                expectedSh: 3,
            }),
        /too small/,
    );

    const largeFile = path.join(dir, 'large.ply');
    const fd = fs.openSync(largeFile, 'w');
    try {
        fs.ftruncateSync(fd, PLY_STREAMING_MIN_BYTES + 1);
    } finally {
        fs.closeSync(fd);
    }
    const result = verifyPlyRoundtrip({
        plyPath: largeFile,
        readLog: '[Task:Read#0] counts: 970948, SH: 3\r\n',
        expectedCount: 970948,
        expectedSh: 3,
    });
    assert.equal(result.count, 970948);
    assert.equal(result.sh, 3);
});
