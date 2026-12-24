import {
    SyntaxKind,
    isBinaryExpression,
    isCallExpression,
    isClassDeclaration,
    isConstructorDeclaration,
    isExpressionStatement,
    isFunctionDeclaration,
    isIdentifier,
    isPropertyAccessExpression,
    isStringLiteral,
    isTryStatement,
} from 'typescript/ast';

export function applyWorkerHostTransforms(tsApi, filePath, source, transforms) {
    const retained = tsApi.createSourceFile(filePath, source);

    try {
        const sourceFile = retained.sourceFile;
        const headers = [];
        const edits = [];

        for (const transform of transforms) {
            const result = transform(sourceFile);

            if (result?.headers) {
                headers.push(...result.headers);
            }

            if (result?.edits) {
                edits.push(...result.edits);
            }
        }

        const transformedSource = applyTextEdits(source, edits);

        return headers.length > 0 ? `${headers.join('\n')}\n${transformedSource}` : transformedSource;
    } finally {
        retained.dispose();
    }
}

export function createWorkerFactoryTransform(workerId, entryLabel) {
    return sourceFile => {
        const workerTry = sourceFile.statements.find(
            statement => isTryStatement(statement) && hasWorkerLoaderRequire(statement.tryBlock),
        );

        if (!workerTry) {
            throw new Error(`Unable to locate worker-loader try/catch block for ${entryLabel}.`);
        }

        const factoryName = findAssignedIdentifier(workerTry.tryBlock);

        if (!factoryName) {
            throw new Error(`Unable to locate worker factory assignment for ${entryLabel}.`);
        }

        return {
            headers: [`import __aholoCreateWorker from ${JSON.stringify(`aholo-inline-worker:${workerId}`)};`],
            edits: [
                {
                    start: workerTry.getStart(sourceFile),
                    end: workerTry.getEnd(),
                    text: `${factoryName} = __aholoCreateWorker;`,
                },
            ],
        };
    };
}

export function guardNavigatorConcurrencyTransform(sourceFile) {
    const node = findFirstNode(
        sourceFile,
        current =>
            isPropertyAccessExpression(current) &&
            isIdentifier(current.expression) &&
            current.expression.text === 'navigator' &&
            current.name.text === 'hardwareConcurrency',
    );

    if (!node) {
        return undefined;
    }

    return {
        edits: [
            {
                start: node.getStart(sourceFile),
                end: node.getEnd(),
                text: '(globalThis.navigator?.hardwareConcurrency ?? 2)',
            },
        ],
    };
}

export function createLazySortWorkerInitTransform(sortWasmAssetId) {
    return sourceFile => {
        const requestFn = sourceFile.statements.find(
            statement => isFunctionDeclaration(statement) && statement.name?.text === 'request',
        );

        if (!requestFn?.body) {
            throw new Error('Unable to locate request() helper in splat-utils/sort.ts.');
        }

        const sorterClass = sourceFile.statements.find(
            statement => isClassDeclaration(statement) && statement.name?.text === 'WorkerSplatSorter',
        );
        const sorterCtor = sorterClass?.members.find(member => isConstructorDeclaration(member));
        const initCall = sorterCtor?.body?.statements.find(
            statement =>
                isExpressionStatement(statement) &&
                isCallExpression(statement.expression) &&
                isIdentifier(statement.expression.expression) &&
                statement.expression.expression.text === 'request' &&
                statement.getText(sourceFile).includes('sort-wasm/sort.js'),
        );

        if (!initCall) {
            throw new Error('Unable to locate WorkerSplatSorter TaskType.Init call in splat-utils/sort.ts.');
        }

        const requestBodyStart = requestFn.body.getStart(sourceFile) + 1;

        return {
            headers: [
                `import __aholoGetSortWasmBlobUrl from ${JSON.stringify(`aholo-inline-blob-url:${sortWasmAssetId}`)};`,
                'let __aholoSortWorkerInitialized = false;',
                'let __aholoSortWorkerShared = false;',
            ],
            edits: [
                {
                    start: requestBodyStart,
                    end: requestBodyStart,
                    text: `
    if (taskType !== TaskType.Init && !__aholoSortWorkerInitialized) {
        __aholoSortWorkerInitialized = true;
        request(TaskType.Init, {
            moduleUrl: __aholoGetSortWasmBlobUrl(),
            shared: __aholoSortWorkerShared,
        }).catch(error => {
            __aholoSortWorkerInitialized = false;
            logger.warn('Failed to initialize splat sort worker', error);
        });
    }`,
                },
                {
                    start: initCall.getStart(sourceFile),
                    end: initCall.getEnd(),
                    text: '__aholoSortWorkerShared = Boolean(this.shared);',
                },
            ],
        };
    };
}

function hasWorkerLoaderRequire(root) {
    return Boolean(
        findFirstNode(
            root,
            node =>
                isCallExpression(node) &&
                isIdentifier(node.expression) &&
                node.expression.text === 'require' &&
                node.arguments.length > 0 &&
                isStringLiteral(node.arguments[0]) &&
                node.arguments[0].text.startsWith('worker-loader?'),
        ),
    );
}

function findAssignedIdentifier(block) {
    for (const statement of block.statements) {
        if (
            isExpressionStatement(statement) &&
            isBinaryExpression(statement.expression) &&
            statement.expression.operatorToken.kind === SyntaxKind.EqualsToken &&
            isIdentifier(statement.expression.left)
        ) {
            return statement.expression.left.text;
        }
    }

    return undefined;
}

function findFirstNode(root, predicate) {
    let match;

    function visit(node) {
        if (match) {
            return;
        }

        if (predicate(node)) {
            match = node;
            return;
        }

        node.forEachChild(visit);
    }

    visit(root);
    return match;
}

function applyTextEdits(source, edits) {
    const sorted = [...edits].sort((left, right) => right.start - left.start);
    let output = source;

    for (const edit of sorted) {
        output = `${output.slice(0, edit.start)}${edit.text}${output.slice(edit.end)}`;
    }

    return output;
}
