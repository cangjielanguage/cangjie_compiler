// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/AST2CHIR/TranslateASTNode/Translator.h"

using namespace Cangjie::CHIR;
using namespace Cangjie;

std::vector<Expression*> Translator::TranslateExclaveBeforeFinally(const AST::ExclaveExpr& exclaveExpr)
{
    // Source exclaves are forbidden in try/catch. This compiler-generated exclave captures a copy-type value,
    // which can safely survive region closure. Read it in the current region, execute finally,
    // then close the region and perform the return conversion inside the exclave.
    auto previous = currentBlock;
    auto value = Visit(*exclaveExpr.body);
    CreateAndAppendTerminator<GoTo>(GetBlockByAST(*exclaveExpr.body), previous);
    CJC_NULLPTR_CHECK(value);
    auto ret = GetReturnValueFromBlockGroup(*blockGroupStack.back());
    CJC_NULLPTR_CHECK(ret);
    auto loc = TranslateLocation(exclaveExpr);
    auto store = CreateAndAppendWrappedStore(*value, *ret, loc);
    auto conversion = FindMovableReturnConversionChain(*store);
    if (conversion.empty()) {
        conversion.emplace_back(store);
    }
    auto beforeFinally = currentBlock;
    currentBlock = CreateBlock();
    // Only signal the return on the path from finally to the exclave, after any cleanup loops.
    auto level = CalculateDelayExitLevelForReturn();
    if (level > 0 && delayExitSignal) {
        UpdateDelayExitSignal(level);
    }
    auto index = static_cast<uint8_t>(ControlType::RETURN);
    finallyContext.top().controlFlowBlocks[index].emplace_back(beforeFinally, currentBlock);
    return conversion;
}

Ptr<Value> Translator::Visit(const AST::ExclaveExpr& exclaveExpr)
{
    CJC_NULLPTR_CHECK(exclaveExpr.body);
    std::vector<Expression*> conversion;
    auto pendingFinally = finallyContext;
    // Rethrow contexts describe finally bodies already being executed, not pending cleanup.
    // A source exclave in such a finally must still evaluate its body after region closure.
    while (!pendingFinally.empty() && rethrowFinallyBlocks.count(pendingFinally.top().finallyBlock) != 0) {
        pendingFinally.pop();
    }
    // A generated copy return in a rethrow clone is still a return: record its control flow even when
    // every finally context is already executing, so it cannot bypass rethrow via a direct store and Exit.
    auto rethrowReturn = !finallyContext.empty() && rethrowReturnExclaves.count(&exclaveExpr) != 0;
    if (!pendingFinally.empty() || rethrowReturn) {
        conversion = TranslateExclaveBeforeFinally(exclaveExpr);
    }
    // 1. Create exclave terminator and body.
    auto subGroup = builder.CreateBlockGroup(*currentBlock->GetTopLevelFunc());
    auto exclave = CreateAndAppendTerminator<Exclave>(currentBlock);
    exclave->InitBody(*subGroup);
    auto loc = TranslateLocation(exclaveExpr);
    exclave->SetDebugLocation(loc);

    // 2. Translate body.
    blockGroupStack.emplace_back(subGroup);
    auto entry = builder.CreateBlock(conversion.empty() ? subGroup : currentBlock->GetParentBlockGroup());
    for (auto it = conversion.rbegin(); it != conversion.rend(); ++it) {
        (*it)->MoveTo(*entry);
    }
    if (!conversion.empty()) {
        entry->MoveTo(*subGroup);
    }
    subGroup->SetEntryBlock(entry);
    const auto& body = exclaveExpr.body;
    CJC_NULLPTR_CHECK(body);
    if (conversion.empty()) {
        auto retValue = Visit(*body);
        CreateAndAppendTerminator<GoTo>(GetBlockByAST(*body), entry);
        // Yield body value as return of the enclosing func/lambda.
        if (retValue != nullptr) {
            if (auto ret = GetReturnValueFromBlockGroup(*blockGroupStack.back())) {
                CreateAndAppendWrappedStore(*retValue, *ret, loc);
            }
        }
    } else {
        currentBlock = entry;
    }
    // 3. Complete the return after finally and region closure.
    auto exit = CreateAndAppendTerminator<Exit>(loc, currentBlock);
    // Body already returned via the store above; this Exit is structural (like a
    // compiler-added return wrapping exclave as the function's last expression).
    exit->Set<SkipCheck>(SkipKind::SKIP_DCE_WARNING);

    // 4. Restore translation context to an unreachable outer block so subsequent
    // statements are not emitted inside the Exclave body.
    blockGroupStack.pop_back();
    currentBlock = CreateBlock();
    return nullptr;
}
