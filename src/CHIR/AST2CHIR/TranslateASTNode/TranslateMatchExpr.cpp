// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/AST2CHIR/TranslateASTNode/Translator.h"
#include "cangjie/CHIR/Utils/Utils.h"

using namespace Cangjie::CHIR;
using namespace Cangjie;

namespace {
void SetSkipDceWarning(const AST::MatchCase& matchCase, Block& body)
{
    if (matchCase.TestAttr(AST::Attribute::UNREACHABLE)) {
        body.Set<SkipCheck>(SkipKind::SKIP_DCE_WARNING);
    }
}
} // namespace

bool Translator::CanOptimizeMatchToSwitch(const AST::MatchExpr& matchExpr)
{
    // The enum pattern and const pattern which match the rules below can be optimized using switch node:
    // 1. no pattern guard
    // 2. no varBindingPattern
    // 3. more than one case and first case is not wildCard pattern.
    // 4. For enum pattern, enum constructor with param that only support FIRST param is type of Int, Uint, Rune.
    //    NOTE: it will generate up to one level of nested switch table.
    //    NOTE: enum type is not std.core's Option.
    // 5. For const pattern, UInt64, UInt32, UInt16, UInt8, Int64, Int32, Int16, Int8 , Rune are supported.
    if (!opts.IsOptimizationExisted(FrontendOptions::OptimizationFlag::SWITCH_OPT)) {
        return false;
    }
    if (matchExpr.matchCases.size() <= 1 ||
        matchExpr.matchCases[0]->patterns[0]->astKind == AST::ASTKind::WILDCARD_PATTERN) {
        return false;
    }
    const auto& type = matchExpr.selector->DataTy();
    bool validSelectorTy = IsOptimizableTy(type) || (type->IsEnum() && IsOptimizableEnumTy(type));
    if (!validSelectorTy) {
        return false;
    }
    for (auto& curCase : matchExpr.matchCases) {
        // Rule1. no pattern guard
        if (curCase->patternGuard) {
            return false;
        }
        // Beware: case cond can have |. for example, case x1|x2:
        for (auto& curPattern : curCase->patterns) {
            // Any wildcard pattern will render cases following it unreachable.
            if (curPattern->astKind == AST::ASTKind::WILDCARD_PATTERN) {
                return true;
            } else if (curPattern->astKind == AST::ASTKind::CONST_PATTERN) {
                continue;
            }
            auto vep = DynamicCast<AST::VarOrEnumPattern>(curPattern.get());
            auto realPatternKind = vep ? vep->pattern->astKind : curPattern->astKind;
            if (realPatternKind != AST::ASTKind::ENUM_PATTERN) {
                return false;
            } else if (vep) {
                // When pattern is 'VarOrEnumPattern' which desugared to enum pattern, it must not have param.
                continue;
            }
            auto enumPattern = StaticCast<AST::EnumPattern*>(curPattern.get());
            if (enumPattern->patterns.empty()) {
                // enum patterns without params do not break any rule
                continue;
            }
            auto firstParamKind = enumPattern->patterns[0]->astKind;
            // Since types of all enum constructor have been checked, the type of constant pattern must be valid.
            if (firstParamKind == AST::ASTKind::WILDCARD_PATTERN || firstParamKind == AST::ASTKind::CONST_PATTERN) {
                continue;
            }
            return false;
        }
    }
    return true;
}

namespace {
void PrintDebugMessage(bool isDebug, const AST::Node& node)
{
    if (!isDebug) {
        return;
    }
    std::string fileStr = " file: " + (node.curFile ? node.curFile->fileName : std::to_string(node.begin.fileID));
    std::string message = "The matchExpr in the" + fileStr + " line:" + std::to_string(node.begin.line) +
        " and the column:" + std::to_string(node.begin.column) + " was optimized by The opt: switchOpt";
    std::cout << message << std::endl;
}

/**
 * Type of match expression may be type of expected target,
 * we need to check all branch for real nothing typed control flow.
 */
inline bool HasTypeOfNothing(const AST::MatchExpr& matchExpr)
{
    if (matchExpr.matchMode) {
        return std::all_of(matchExpr.matchCases.cbegin(), matchExpr.matchCases.cend(),
            [](auto& it) { return it->GetTy()->IsNothing(); });
    } else {
        return std::all_of(matchExpr.matchCaseOthers.cbegin(), matchExpr.matchCaseOthers.cend(),
            [](auto& it) { return it->GetTy()->IsNothing(); });
    }
}

inline SourceExpr GetSourceExprByMatchExpr(const AST::MatchExpr& matchExpr)
{
    if (matchExpr.sugarKind == AST::Expr::SugarKind::QUEST) {
        return SourceExpr::QUEST;
    }
    return SourceExpr::MATCH_EXPR;
}

} // namespace

Ptr<Value> Translator::Visit(const AST::MatchExpr& matchExpr)
{
    auto matchTy = TranslateType(matchExpr.GetTy());
    Ptr<Value> retVal = HasTypeOfNothing(matchExpr) || matchTy->IsUnit() || matchTy->IsNothing() ? nullptr :
        CreateAndAppendExpression<Allocate>(builder.GetType<RefType>(matchTy), matchTy, currentBlock)->GetResult();
    if (matchExpr.matchMode) {
        if (CanOptimizeMatchToSwitch(matchExpr)) {
            PrintDebugMessage(opts.chirDebugOptimizer, matchExpr);
            TranslateMatchAsTable(matchExpr, retVal);
        } else {
            TranslateMatchWithSelector(matchExpr, retVal);
        }
    } else {
        TranslateConditionMatches(matchExpr, retVal);
    }
    // When match expr have type of 'Unit' or 'Nothing', the alloca can be ignored, directly return literal.
    // And all store to 'retVal' alloca is ignored.
    if (!retVal) {
        return nullptr;
    } else {
        return CreateAndAppendExpression<Load>(matchTy, retVal, currentBlock)->GetResult();
    }
}

void Translator::TranslateMatchWithSelector(const AST::MatchExpr& matchExpr, Ptr<Value> retVal)
{
    auto selectorVal = TranslateExprArg(*matchExpr.selector);
    SetSkipPrintWarning(*selectorVal);
    auto endBlock = CreateBlock();
    // A detached continuation after an all-terminating match uses the match range as its diagnostic root.
    endBlock->SetDebugLocation(TranslateLocation(matchExpr));
    size_t caseNum = matchExpr.matchCases.size();
    bool needScope = matchExpr.sugarKind != AST::Expr::SugarKind::IS && matchExpr.sugarKind != AST::Expr::SugarKind::AS;
    std::optional<ScopeContext> context;
    if (needScope) {
        context.emplace(*this);
    }
    const auto& originLoc = TranslateLocation(matchExpr);
    SourceExpr sourceExpr = GetSourceExprByMatchExpr(matchExpr);
    /*
     * Each source case is lowered to a pattern corridor whose failure block becomes the entry of the next case:
     *   pattern --true--> guard --true--> body
     *      |                 |
     *      +------false------+--> next case
     * MATCH_CASE marks only the final edge crossing a source-case boundary. Conditions inside one pattern retain
     * MATCH_EXPR, otherwise an unreachable inner condition would make every later case look unreachable.
     */
    for (size_t i = 0; i < caseNum; ++i) {
        if (needScope) {
            context->ScopePlus();
        }
        auto current = matchExpr.matchCases[i].get();
        // Intermediate case failures enter the next source case. The last case and non-match sugar keep their
        // original source kind because their failure edge exits this match lowering.
        SourceExpr caseSourceExpr = needScope && sourceExpr == SourceExpr::MATCH_EXPR && i + 1 < caseNum
            ? SourceExpr::MATCH_CASE
            : sourceExpr;
        std::optional<DebugLocation> matchedBlockLoc;
        if (current->patternGuard) {
            // Pattern failure makes the whole guarded case unreachable, so diagnose its complete source head.
            matchedBlockLoc.emplace(TranslateLocation(current->patterns.front()->begin, current->patternGuard->end));
        }
        // Generate case pattern condition and set var pattern symbol.
        auto patternEntry = currentBlock;
        auto [falseBlock, trueBlock] = current->patterns.size() == 1
            ? TranslateNestingCasePattern(*current->patterns[0], selectorVal, originLoc, caseSourceExpr,
                matchedBlockLoc ? &*matchedBlockLoc : nullptr)
            : TranslateOrPattern(current->patterns, selectorVal, originLoc, caseSourceExpr);
        if (sourceExpr != SourceExpr::QUEST && matchedBlockLoc && current->patterns.size() > 1) {
            // The entry and shared true block represent the complete or-pattern; alternatives keep their own ranges.
            patternEntry->SetDebugLocation(*matchedBlockLoc);
            trueBlock->SetDebugLocation(*matchedBlockLoc);
        }
        TranslatePatternGuard(*current, falseBlock, trueBlock, caseSourceExpr, originLoc);
        if (sourceExpr == SourceExpr::QUEST && i == 0) {
            CJC_ASSERT(caseNum == 2); // 2 denote than QUEST has two cases.
            if (!matchExpr.matchCases[1]->exprOrDecls->body.empty()) {
                const auto& loc1 = TranslateLocation(matchExpr.matchCases[1]->exprOrDecls->body.front()->begin,
                    matchExpr.matchCases[1]->exprOrDecls->body.back()->end);
                falseBlock->SetDebugLocation(loc1);
            }
            CJC_ASSERT(trueBlock->GetPredecessors().size() == 1);
            const auto& loc2 = TranslateLocation(*matchExpr.matchCases[0]);
            trueBlock->GetPredecessors()[0]->SetDebugLocation(loc2);
        }
        auto currentBody = TranslateMatchCaseBody(*current->exprOrDecls, retVal, endBlock);
        SetSkipDceWarning(*current, *currentBody);
        CreateAndAppendTerminator<GoTo>(currentBody, trueBlock);
        if (i == caseNum - 1) {
            if (!retVal && endBlock->GetPredecessors().empty()) {
                // A Unit/Nothing match used as a statement has no normal continuation when every case terminates.
                // Value-producing matches keep their continuation for the enclosing expression to diagnose.
                CreateAndAppendTerminator<Exit>(falseBlock)->Set<SkipCheck>(SkipKind::SKIP_DCE_WARNING);
            } else {
                CreateAndAppendTerminator<GoTo>(endBlock, falseBlock);
            }
            // Last falseBlocks for all cases is unreachable, marking for later analysis.
            falseBlock->EnableAttr(Attribute::UNREACHABLE);
        } else {
            currentBlock = falseBlock;
        }
    }
    // Update block at the end.
    currentBlock = endBlock;
}

void Translator::TranslateMatchGuardCondition(
    const AST::Expr& condition, Ptr<Block> trueBlock, Ptr<Block> falseBlock, SourceExpr sourceExpr)
{
    /*
     * Preserve short-circuit structure. For `a || b`, only failure of `b` rejects the source case; for `a && b`,
     * either failure does. A desugared guard remains one unit because its temporaries belong to that expression.
     */
    if (!condition.desugarExpr) {
        if (auto parenExpr = DynamicCast<AST::ParenExpr>(&condition)) {
            TranslateMatchGuardCondition(*parenExpr->expr, trueBlock, falseBlock, sourceExpr);
            return;
        }
        if (auto binaryExpr = DynamicCast<AST::BinaryExpr>(&condition);
            binaryExpr && (binaryExpr->op == TokenKind::AND || binaryExpr->op == TokenKind::OR)) {
            auto rightBlock = CreateBlock();
            if (binaryExpr->op == TokenKind::AND) {
                TranslateMatchGuardCondition(*binaryExpr->leftExpr, rightBlock, falseBlock, sourceExpr);
            } else {
                // The left false edge stays in this case; the right operand owns the case-failure edge.
                TranslateMatchGuardCondition(
                    *binaryExpr->leftExpr, trueBlock, rightBlock, SourceExpr::MATCH_EXPR);
            }
            currentBlock = rightBlock;
            TranslateMatchGuardCondition(*binaryExpr->rightExpr, trueBlock, falseBlock, sourceExpr);
            return;
        }
    }
    // Expression lowering may advance currentBlock, so mark both ends of the guard corridor.
    currentBlock->EnableAttr(Attribute::MATCH_PATTERN);
    auto cond = TranslateExprArg(condition);
    currentBlock->EnableAttr(Attribute::MATCH_PATTERN);
    CreateWrappedBranch(sourceExpr, cond, trueBlock, falseBlock, currentBlock);
}

/**
 * Translate pattern guard if existed, and update @p 'trueBlock'. Keep @p sourceExpr on the generated branch so
 * unreachable checking can distinguish match guards from ordinary control flow.
 */
void Translator::TranslatePatternGuard(
    const AST::MatchCase& matchCase, Ptr<Block> falseBlock, Ptr<Block>& trueBlock, SourceExpr sourceExpr,
    const DebugLocation& originLoc)
{
    if (!matchCase.patternGuard) {
        return;
    }
    currentBlock = trueBlock;
    auto guardBlock = currentBlock;
    auto newTrueBlock = CreateBlock();
    const auto& guardLoc = TranslateLocation(*matchCase.patternGuard);
    if (sourceExpr != SourceExpr::QUEST && !originLoc.IsInvalidPos()) {
        newTrueBlock->SetDebugLocation(guardLoc);
    }
    guardBlock->EnableAttr(Attribute::MATCH_PATTERN);
    for (auto predecessor : guardBlock->GetPredecessors()) {
        if (auto goTo = DynamicCast<GoTo>(predecessor->GetTerminator())) {
            goTo->EnableAttr(Attribute::MATCH_PATTERN);
        }
    }
    TranslateMatchGuardCondition(*matchCase.patternGuard, newTrueBlock, falseBlock, sourceExpr);
    trueBlock = newTrueBlock;
}

Block* Translator::TranslateMatchCaseBody(
    const AST::Block& caseBody, Ptr<Value> retVal, Ptr<Block> endBlock)
{
    auto loc = caseBody.rightCurlPos.IsZero() ? caseBody.body.empty() ? TranslateLocation(caseBody.end, caseBody.end)
        : TranslateLocation(*caseBody.body.back()) : TranslateLocation(caseBody);
    TranslateSubExprToLoc(caseBody, retVal, loc);
    auto currentBody = GetBlockByAST(caseBody);
    /*
     * Translation can leave currentBlock at a detached continuation after return/throw. Connect only a continuation
     * reachable from the case entry; terminate a detached block so later cases cannot inherit it as a predecessor.
     */
    auto reachable = TopologicalSort(currentBody);
    if (std::find(reachable.begin(), reachable.end(), currentBlock) != reachable.end()) {
        CJC_ASSERT(currentBlock->GetTerminator() == nullptr);
        CreateAndAppendTerminator<GoTo>(endBlock, currentBlock);
    } else {
        CJC_ASSERT(currentBlock->GetTerminator() == nullptr);
        CreateAndAppendTerminator<Exit>(loc, currentBlock)->Set<SkipCheck>(SkipKind::SKIP_DCE_WARNING);
    }
    // Return the free block for connecting control flow at outside.
    return currentBody;
}

namespace {
uint64_t GetConstPatternVal(const AST::ConstPattern& constPattern)
{
    auto litExpr = StaticCast<AST::LitConstExpr*>(constPattern.literal.get());
    auto ty = litExpr->GetTy();
    uint64_t curVal = 0;
    if (ty->IsSignedInteger()) {
        // Support const pattern, include Int64, Int32, Int16, Int8
        curVal = static_cast<uint64_t>(litExpr->constNumValue.asInt.Int64());
    } else if (ty->IsUnsignedInteger()) {
        // Support const pattern, include UInt64, UInt32, UInt16, UInt8
        curVal = litExpr->constNumValue.asInt.Uint64();
    } else if (ty->IsRune()) {
        curVal = static_cast<uint64_t>(litExpr->codepoint[0]);
    } else if (ty->IsBoolean()) {
        curVal = static_cast<uint64_t>(litExpr->constNumValue.asBoolean);
    } else {
        // 'String' and floating type should not enter this function.
        InternalError("unsupported const pattern type: ", ty->String());
    }
    return curVal;
}

const AST::EnumPattern& GetRealEnumPattern(const AST::Pattern& pattern)
{
    CJC_ASSERT(pattern.astKind == AST::ASTKind::VAR_OR_ENUM_PATTERN || pattern.astKind == AST::ASTKind::ENUM_PATTERN);
    if (auto vep = DynamicCast<AST::VarOrEnumPattern>(&pattern)) {
        return StaticCast<AST::EnumPattern>(*vep->pattern);
    } else {
        return StaticCast<AST::EnumPattern>(pattern);
    }
}

bool IsOptimizableEnumPatterns(const std::vector<OwnedPtr<AST::Pattern>>& patterns)
{
    for (auto& it : patterns) {
        CJC_ASSERT(it->astKind == AST::ASTKind::VAR_OR_ENUM_PATTERN || it->astKind == AST::ASTKind::ENUM_PATTERN);
        auto ep = DynamicCast<AST::EnumPattern>(it.get());
        // When enum sub pattern contains any of non-wildcard pattern, current or-pattern cannot be optimized.
        if (ep && std::any_of(ep->patterns.cbegin(), ep->patterns.cend(), [](auto& sub) {
                return sub->astKind != AST::ASTKind::WILDCARD_PATTERN;
            })) {
            return false;
        }
    }
    return true;
}
} // namespace

uint64_t Translator::GetEnumPatternID(const AST::EnumPattern& enumPattern)
{
    auto target = enumPattern.constructor->GetTarget();
    return GetEnumCtorId(*target);
}

uint64_t Translator::GetEnumCtorId(const AST::Decl& target)
{
    CJC_ASSERT(target.outerDecl && target.outerDecl->astKind == AST::ASTKind::ENUM_DECL);
    auto enumDecl = StaticCast<AST::EnumDecl>(target.outerDecl);
    for (uint64_t i = 0; i < enumDecl->constructors.size(); ++i) {
        if (enumDecl->constructors[i].get() == &target) {
            return i;
        }
    }
    CJC_ABORT(); // Target must existed inside enum constructors.
    return 0;
}

// Sub-pattern of or-pattern must not introduce new variable.
std::pair<Ptr<Block>, Ptr<Block>> Translator::TranslateOrPattern(
    const std::vector<OwnedPtr<AST::Pattern>>& patterns, Ptr<Value> selectorVal, const DebugLocation& originLoc,
    SourceExpr sourceExpr)
{
    CJC_ASSERT(patterns.size() > 1);
    // Or-pattern can only connect same type of patterns without nesting var pattern.
    auto patternKind = patterns[0]->astKind;
    if (patternKind == AST::ASTKind::WILDCARD_PATTERN) {
        auto trueBlock = CreateBlock();
        CreateAndAppendTerminator<GoTo>(trueBlock, currentBlock);
        return {CreateBlock(), trueBlock};
    } else if (patternKind == AST::ASTKind::CONST_PATTERN) {
        if (patterns[0]->GetTy()->IsString() || patterns[0]->GetTy()->IsFloating()) {
            return TranslateComplicatedOrPattern(patterns, selectorVal, originLoc, sourceExpr);
        } else if (patterns[0]->GetTy()->IsUnit()) {
            // unit literal is always match
            auto trueBlock = CreateBlock();
            CreateAndAppendTerminator<GoTo>(trueBlock, currentBlock);
            return {CreateBlock(), trueBlock};
        }
        std::set<uint64_t> values; // Switch case cannot be duplicated (llvm ir restriction).
        for (auto& it : patterns) {
            values.emplace(GetConstPatternVal(StaticCast<AST::ConstPattern>(*it)));
        }
        return TranslateConstantMultiOr(Utils::SetToVec<uint64_t>(values), selectorVal, sourceExpr);
    } else if (patternKind == AST::ASTKind::TUPLE_PATTERN || patternKind == AST::ASTKind::TYPE_PATTERN) {
        return TranslateComplicatedOrPattern(patterns, selectorVal, originLoc, sourceExpr);
    }
    CJC_ASSERT(patternKind == AST::ASTKind::VAR_OR_ENUM_PATTERN || patternKind == AST::ASTKind::ENUM_PATTERN);
    if (IsOptimizableEnumPatterns(patterns)) {
        std::set<uint64_t> values;
        for (auto& it : patterns) {
            values.emplace(GetEnumPatternID(GetRealEnumPattern(*it)));
        }
        return TranslateConstantMultiOr(
            Utils::SetToVec<uint64_t>(values), GetEnumIDValue(patterns[0]->GetTy(), selectorVal), sourceExpr);
    }
    return TranslateComplicatedOrPattern(patterns, selectorVal, originLoc, sourceExpr);
}

Ptr<Value> Translator::GetEnumIDValue(AST::ModalTy ty, Ptr<Value> selectorVal)
{
    CJC_ASSERT(ty && ty->kind == AST::TypeKind::TYPE_ENUM);
    auto enumDecl = StaticCast<AST::EnumDecl>(AST::Ty::GetDeclOfTy(ty));
    // The discriminator field's data type is Bool/UInt32; the CHIR checker propagates the
    // enum value's modal onto the field result (see GetFieldOfType), so the result type
    // must carry the enum value's modal here too.
    auto selectorType = builder.WithModal(
        GetSelectorType(StaticCast<AST::EnumTy>(*ty)), selectorVal->GetType()->StripAllRefs()->GetModalInfo());
    if (!enumDecl->hasArguments) {
        return CreateWrappedTypeCast(selectorType, GetDerefedValue(selectorVal), currentBlock)->GetResult();
    }
    return CreateAndAppendExpression<Field>(
        selectorType, selectorVal, std::vector<uint64_t>{0}, currentBlock)->GetResult();
}

std::pair<Ptr<Block>, Ptr<Block>> Translator::TranslateConstantMultiOr(
    const std::vector<uint64_t> values, Ptr<Value> value, SourceExpr sourceExpr)
{
    auto falseBlock = CreateBlock();
    auto trueBlock = CreateBlock();
    std::vector<Block*> succs(values.size(), trueBlock);
    if (sourceExpr == SourceExpr::MATCH_EXPR || sourceExpr == SourceExpr::MATCH_CASE) {
        currentBlock->EnableAttr(Attribute::MATCH_PATTERN);
    }
    auto multiBranch = CreateAndAppendTerminator<MultiBranch>(
        TypeCastOrBoxIfNeeded(*value, *builder.GetUInt64Ty(), value->GetDebugLocation(), false),
        falseBlock, values, succs, currentBlock);
    multiBranch->SetSourceExpr(sourceExpr);
    return {falseBlock, trueBlock};
}

// Sub-pattern of or-pattern must not introduce new variable.
std::pair<Ptr<Block>, Ptr<Block>> Translator::TranslateComplicatedOrPattern(
    const std::vector<OwnedPtr<AST::Pattern>>& patterns, const Ptr<Value> selectorVal,
    const DebugLocation& originLoc, SourceExpr sourceExpr)
{
    CJC_ASSERT(patterns.size() > 1);
    /*
     * Or-pattern alternatives share success, but their failures form a chain. Only the final failure enters the next
     * source case, so earlier alternatives use MATCH_EXPR and the final alternative keeps the caller's source kind.
     */
    auto trueBlock = CreateBlock();
    for (size_t i = 0; i < patterns.size(); ++i) {
        // Earlier failures continue the or-pattern; only the final failure leaves the enclosing condition.
        auto patternSourceExpr = i + 1 == patterns.size() ? sourceExpr : SourceExpr::MATCH_EXPR;
        auto [innerFalse, innerTrue] =
            TranslateNestingCasePattern(*patterns[i], selectorVal, originLoc, patternSourceExpr);
        auto bridge = CreateAndAppendTerminator<GoTo>(trueBlock, innerTrue);
        if (patternSourceExpr == SourceExpr::MATCH_EXPR || patternSourceExpr == SourceExpr::MATCH_CASE) {
            bridge->EnableAttr(Attribute::MATCH_PATTERN);
        }
        currentBlock = innerFalse;
    }
    return {currentBlock, trueBlock};
}

// NOTE: 'blocks' is pair of {final matched block, next condition block}
// 'enum pattern''s element value should be generated in 'next condition block'.
// 'var pattern''s typecast should be generated in 'final matched block'.
Ptr<Value> Translator::DispatchingPattern(std::queue<std::pair<Ptr<const AST::Pattern>, Ptr<Value>>>& queue,
    const std::pair<Ptr<Block>, Ptr<Block>>& blocks, const DebugLocation& originLoc)
{
    auto [pattern, value] = queue.front();
    queue.pop();
    Ptr<Value> cond = nullptr;
    switch (pattern->astKind) {
        case AST::ASTKind::VAR_OR_ENUM_PATTERN:
            queue.push(std::make_pair(StaticCast<AST::VarOrEnumPattern>(pattern)->pattern.get(), value));
            break;
        case AST::ASTKind::VAR_PATTERN:
            HandleVarPattern(*StaticCast<AST::VarPattern>(pattern), value, blocks.first);
            break;
        case AST::ASTKind::WILDCARD_PATTERN:
            break;
        case AST::ASTKind::TUPLE_PATTERN:
            CollectingSubPatterns(pattern->GetTy(), StaticCast<AST::TuplePattern>(pattern)->patterns, value, queue);
            break;
        case AST::ASTKind::ENUM_PATTERN:
            cond = HandleEnumPattern(*StaticCast<AST::EnumPattern>(pattern), value, queue, blocks.second, originLoc);
            break;
        case AST::ASTKind::TYPE_PATTERN:
            cond = HandleTypePattern(*StaticCast<AST::TypePattern>(pattern), value, queue);
            break;
        case AST::ASTKind::CONST_PATTERN:
            cond = HandleConstPattern(*StaticCast<AST::ConstPattern>(pattern), value, originLoc);
            break;
        default: {
            InternalError("translating unsupported pattern");
        }
    }
    return cond;
}

std::pair<Ptr<Block>, Ptr<Block>> Translator::TranslateNestingCasePattern(const AST::Pattern& pattern,
    const Ptr<Value> selectorVal, const DebugLocation& originLoc, const SourceExpr& sourceExpr,
    const DebugLocation* matchedBlockLoc)
{
    auto falseBlock = CreateBlock();
    auto trueBlock = CreateBlock();
    std::queue<std::pair<Ptr<const AST::Pattern>, Ptr<Value>>> queue;
    queue.push(std::make_pair(&pattern, selectorVal));
    auto newBlock = CreateBlock();
    const auto& patternLoc = TranslateLocation(pattern);
    if (sourceExpr != SourceExpr::QUEST) {
        currentBlock->SetDebugLocation(matchedBlockLoc ? *matchedBlockLoc : patternLoc);
    }
    if (sourceExpr == SourceExpr::MATCH_EXPR || sourceExpr == SourceExpr::MATCH_CASE) {
        currentBlock->EnableAttr(Attribute::MATCH_PATTERN);
    }
    while (!queue.empty()) {
        // Typecast of varPattern must be generated at the real trueBlock.
        auto cond = DispatchingPattern(queue, {trueBlock, newBlock}, originLoc);
        if (cond) {
            auto nextBlock = queue.empty() ? trueBlock : newBlock;
            if (sourceExpr != SourceExpr::QUEST) {
                nextBlock->SetDebugLocation(matchedBlockLoc ? *matchedBlockLoc : patternLoc);
            }
            if (sourceExpr == SourceExpr::MATCH_EXPR || sourceExpr == SourceExpr::MATCH_CASE) {
                nextBlock->EnableAttr(Attribute::MATCH_PATTERN);
            }
            CreateWrappedBranch(sourceExpr, GetDerefedValue(cond), nextBlock, falseBlock, currentBlock);
            currentBlock = nextBlock;
            if (!queue.empty()) {
                newBlock = CreateBlock();
            }
        } else if (queue.empty()) {
            if (sourceExpr != SourceExpr::QUEST) {
                currentBlock->SetDebugLocation(matchedBlockLoc ? *matchedBlockLoc : patternLoc);
            }
            auto bridge = CreateAndAppendTerminator<GoTo>(trueBlock, currentBlock);
            if (sourceExpr == SourceExpr::MATCH_EXPR || sourceExpr == SourceExpr::MATCH_CASE) {
                bridge->EnableAttr(Attribute::MATCH_PATTERN);
                trueBlock->EnableAttr(Attribute::MATCH_PATTERN);
            }
        }
    }
    newBlock->RemoveSelfFromBlockGroup();
    return {falseBlock, trueBlock};
}

void Translator::CollectingSubPatterns(AST::ModalTy patternTy,
    const std::vector<OwnedPtr<AST::Pattern>>& patterns, const Ptr<Value> value,
    std::queue<std::pair<Ptr<const AST::Pattern>, Ptr<Value>>>& queue, unsigned offset)
{
    if (patterns.empty()) {
        return;
    }
    // Expand patterns and push to queue.
    std::vector<uint64_t> indexes;
    auto funcTy = DynamicCast<AST::FuncTy>(patternTy.Ty());
    // NOTE: When expected pattern type is type of function, current is destructing Enum
    // that we can only load first level field here.
    bool isEnumField = funcTy != nullptr;
    using CollectFnType = std::function<void(Ptr<const AST::Pattern>, AST::ModalTy)>;
    CollectFnType collectRecursively = [this, &indexes, &queue, &collectRecursively, &value, isEnumField](
                                           auto pattern, auto ty) {
        if (pattern->astKind == AST::ASTKind::WILDCARD_PATTERN) {
            // When sub-pattern is wildcard pattern, the 'value' will be ignored.
            queue.push(std::make_pair(pattern, value));
            return;
        }
        auto tp = DynamicCast<AST::TuplePattern>(pattern);
        if (!tp || isEnumField) {
            (void)ty;
            // Prefer GetFieldOfType so modal on the base (e.g. Enum/Tuple @local?) is
            // propagated onto the Field result, consistent with CHIRChecker::CheckField.
            Type* elementTy = value->GetType();
            for (auto idx : indexes) {
                elementTy = GetFieldOfType(*elementTy, idx, builder);
                CJC_NULLPTR_CHECK(elementTy);
            }
            auto elementVal = CreateAndAppendExpression<Field>(elementTy, value, indexes, currentBlock)->GetResult();
            queue.push(std::make_pair(pattern, elementVal));
            return;
        }
        for (size_t i = 0; i < tp->patterns.size(); i++) {
            indexes.emplace_back(i);
            collectRecursively(tp->patterns[i].get(), tp->GetTy()->typeArgs[i]);
            indexes.pop_back();
        }
    };
    const auto& typeArgs = funcTy ? funcTy->paramTys : patternTy->typeArgs;
    CJC_ASSERT(typeArgs.size() == patterns.size());
    for (size_t i = 0; i < patterns.size(); i++) {
        // First accessing should adding the offset.
        indexes.emplace_back(i + offset);
        collectRecursively(patterns[i].get(), typeArgs[i]);
        indexes.pop_back();
    }
}

void Translator::HandleVarPattern(
    const AST::VarPattern& varPattern, const Ptr<Value> value, const Ptr<Block>& trueBlock)
{
    auto backupBlock = currentBlock;
    // NOTE: typecast should be generated in the 'matched' block.
    currentBlock = trueBlock;
    auto val =
        varPattern.desugarExpr ? GetDerefedValue(value, TranslateLocation(varPattern)) : value;
    auto varType = TranslateType(varPattern.GetTy());
    const auto& loc = TranslateLocation(varPattern);
    if (opts.enableCompileDebug || opts.enableCoverage) {
        // When debug is enabled, the debug info of variable decl must be assigned with an alloca reference.
        // NOTE: debug should be generated inside 'trueBlock'.
        auto alloca =
            CreateAndAppendExpression<Allocate>(builder.GetType<RefType>(varType), varType, trueBlock)->GetResult();
        // NOTE: scope info of debug location for var pattern in enum switch case should following match case body,
        // should not use current scope info.
        if (!varPattern.varDecl->TestAttr(AST::Attribute::COMPILER_ADD)) {
            alloca->SetSrcCodeIdentifier(varPattern.varDecl->identifier);
            CreateAndAppendExpression<Debug>(
                loc, builder.GetUnitTy(), alloca, varPattern.varDecl->identifier, trueBlock);
        }
        CreateAndAppendWrappedStore(*val, *alloca, *trueBlock, loc);
        val = CreateAndAppendExpression<Load>(varType, alloca, trueBlock)->GetResult();
    } else {
        val = TypeCastOrBoxIfNeeded(*val, *varType, loc);
    }
    val->EnableAttr(Attribute::READONLY);
    currentBlock = backupBlock;
    if (varPattern.desugarExpr) {
        // Mapping 'desugarExpr' for boxing/unboxing case.
        // The 'value' will be alloca of expected type for unboxing and real type for boxing case.
        exprValueTable.Set(*varPattern.desugarExpr, *val);
    } else {
        SetSymbolTable(*varPattern.varDecl, *val);
    }
}

Ptr<Value> Translator::CastEnumValueToConstructorTupleType(Ptr<Value> enumValue, const AST::EnumPattern& enumPattern)
{
    auto target = enumPattern.constructor->GetTarget();
    CJC_ASSERT(target->outerDecl && target->outerDecl->astKind == AST::ASTKind::ENUM_DECL);
    std::vector<Type*> resTypes = {GetSelectorType(StaticCast<AST::EnumTy>(*target->outerDecl->GetTy()))};
    std::vector<AST::ModalTy> paramTys;
    if (auto funcTy = DynamicCast<AST::FuncTy*>(enumPattern.constructor->DataTy())) {
        paramTys = funcTy->paramTys;
    } else {
        paramTys.reserve(enumPattern.constructor->GetTy()->TyArgs().size());
        for (auto gTy : enumPattern.constructor->GetTy()->TyArgs()) {
            paramTys.emplace_back(AST::ModalTy{gTy});
        }
    }
    for (auto ty : paramTys) {
        resTypes.emplace_back(TranslateType(ty));
    }
    auto tupleTy = builder.WithModal(
        builder.GetType<TupleType>(resTypes), enumValue->GetType()->StripAllRefs()->GetModalInfo());
    auto res = TypeCastOrBoxIfNeeded(*enumValue, *tupleTy, enumValue->GetDebugLocation());
    auto enumId = GetEnumPatternID(enumPattern);
    res->Set<EnumCaseIndex>(enumId);
    return res;
}

Ptr<Value> Translator::HandleEnumPattern(const AST::EnumPattern& enumPattern, Ptr<Value> value,
    std::queue<std::pair<Ptr<const AST::Pattern>, Ptr<Value>>>& queue, const Ptr<Block>& trueBlock,
    const DebugLocation& originLoc)
{
    auto enumIdx = GetEnumIDValue(enumPattern.GetTy(), value);
    auto selectorTy = GetSelectorType(StaticCast<AST::EnumTy>(*enumPattern.GetTy()));
    auto enumId = GetEnumPatternID(enumPattern);

    auto constExpr = (selectorTy->IsBoolean()
            ? CreateAndAppendConstantExpression<BoolLiteral>(
                  selectorTy, *currentBlock, static_cast<bool>(enumId))
            : CreateAndAppendConstantExpression<IntLiteral>(selectorTy, *currentBlock, enumId));
    LocalVar* idValue = constExpr->GetResult();
    auto cond = CreateAndAppendExpression<BinaryExpression>(
        originLoc, builder.GetBoolTy(), BinaryExprKind::EQUAL, enumIdx, idValue, currentBlock)
                    ->GetResult();
    CJC_ASSERT(value->GetType()->IsEnum());
    // Set current to 'trueBlock' for generating enum element.
    auto backBlock = currentBlock;
    currentBlock = trueBlock;
    if (!enumPattern.patterns.empty()) {
        value = CastEnumValueToConstructorTupleType(value, enumPattern);
    }
    // Enum pattern's field has offset '1' that index 0 is the id of the enum constructor.
    CollectingSubPatterns(enumPattern.constructor->GetTy(), enumPattern.patterns, value, queue, 1);
    currentBlock = backBlock;
    return cond;
}

Type* Translator::GetSelectorType(const AST::EnumTy& ty) const
{
    auto kind = Cangjie::CHIR::GetSelectorType(*ty.decl);
    return builder.GetChirContext().ToSelectorType(kind);
}

Ptr<Value> Translator::HandleConstPattern(
    const AST::ConstPattern& constPattern, Ptr<Value> value, const DebugLocation& originLoc)
{
    if (constPattern.operatorCallExpr == nullptr) {
        auto litVal = TranslateExprArg(*constPattern.literal);
        SetSkipPrintWarning(*litVal);
        return CreateAndAppendExpression<BinaryExpression>(
            originLoc, builder.GetBoolTy(), BinaryExprKind::EQUAL, value, litVal, currentBlock)
            ->GetResult();
    } else {
        // AST desugared the base of 'operatorCallExpr' as a special dummy node.
        // So we need to set the value of 'base' here to avoid translating invalid base of call.
        auto base = StaticCast<AST::MemberAccess>(
            StaticCast<AST::CallExpr>(constPattern.operatorCallExpr.get())->baseFunc.get())
                        ->baseExpr.get();
        exprValueTable.Set(*base, *value);
        return TranslateExprArg(*constPattern.operatorCallExpr);
    }
}

Ptr<Value> Translator::HandleTypePattern(const AST::TypePattern& typePattern, Ptr<Value> value,
    std::queue<std::pair<Ptr<const AST::Pattern>, Ptr<Value>>>& queue)
{
    if (typePattern.matchBeforeRuntime) {
        if (typePattern.desugarExpr) {
            // Upcast boxing case.
            CJC_NULLPTR_CHECK(typePattern.desugarVarPattern);
            SetSymbolTable(*typePattern.desugarVarPattern->varDecl, *value);
            auto newVal = TranslateExprArg(*typePattern.desugarExpr);
            queue.push(std::make_pair(typePattern.pattern.get(), newVal));
        } else if (typePattern.pattern->astKind == AST::ASTKind::VAR_PATTERN) {
            queue.push(std::make_pair(typePattern.pattern.get(), value));
        } // If sub pattern is varPattern, the 'value' can be ignored.
        // When pattern is always matched, do not return condition value.
        return nullptr;
    }
    auto targetTy = TranslateType(typePattern.type->GetTy());
    queue.push(std::make_pair(typePattern.pattern.get(), value));
    if (typePattern.needRuntimeTypeCheck) {
        return CreateAndAppendExpression<InstanceOf>(builder.GetBoolTy(), value, targetTy, currentBlock)->GetResult();
    } else {
        // When 'matchBeforeRuntime' and 'needRuntimeTypeCheck' are both false, the brans is unreachable.
        auto expr = CreateAndAppendConstantExpression<BoolLiteral>(builder.GetBoolTy(), *currentBlock, false);
        return expr->GetResult();
    }
}

void Translator::TranslateConditionMatches(const AST::MatchExpr& matchExpr, Ptr<Value> retVal)
{
    auto endBlock = CreateBlock();
    bool isStillReachable = true;
    size_t caseSize = matchExpr.matchCaseOthers.size();
    for (size_t i = 0; i < caseSize; ++i) {
        auto current = matchExpr.matchCaseOthers[i].get();
        ScopeContext context(*this);
        auto baseBlock = currentBlock;
        auto currentBody = TranslateMatchCaseBody(*current->exprOrDecls, retVal, endBlock);
        if (!isStillReachable) {
            continue;
        } else if (current->matchExpr->astKind == AST::ASTKind::WILDCARD_EXPR) {
            CreateAndAppendTerminator<GoTo>(currentBody, baseBlock);
            // All cases after wildcard expr are unreachable.
            isStillReachable = false;
        } else {
            currentBlock = baseBlock;
            auto nextBlock = CreateBlock();
            auto cond = TranslateExprArg(*current->matchExpr);
            // Create condition brach in base block and create else block as next case block.
            CreateAndAppendTerminator<Branch>(cond, currentBody, nextBlock, currentBlock);
            currentBlock = nextBlock;
            if (i == caseSize - 1) {
                // Latest 'currentBlock' for all cases is unreachable, marking for later analysis.
                currentBlock->EnableAttr(Attribute::UNREACHABLE);
            }
        }
    }
    // Update block at the end.
    currentBlock = endBlock;
}

namespace {
bool WithoutEnumSubPattern(const AST::MatchExpr& match)
{
    for (auto& curCase : match.matchCases) {
        for (auto& subPattern : curCase->patterns) {
            if (subPattern->astKind != AST::ASTKind::ENUM_PATTERN) {
                continue;
            }
            auto enumPattern = StaticCast<AST::EnumPattern*>(subPattern.get());
            if (!enumPattern->patterns.empty()) {
                return false;
            }
        }
    }
    return true;
}

Block* CreateUnreachableMatchDefaultBlock(CHIRBuilder& builder, BlockGroup* parentGroup)
{
    auto block = builder.CreateBlock(parentGroup);
    CreateAndAppendTerminator<Exit>(builder, block);
    block->EnableAttr(Attribute::UNREACHABLE);
    return block;
}

template <typename T, typename K>
std::pair<std::vector<T>, std::vector<K>> ConvertFromMapToVectors(const std::map<T, K>& inMap)
{
    std::vector<T> keys;
    std::vector<K> values;
    for (auto [key, value] : inMap) {
        keys.emplace_back(key);
        values.emplace_back(value);
    }
    return {keys, values};
}
} // namespace

uint64_t Translator::GetJumpablePatternVal(const AST::Pattern& pattern)
{
    CJC_ASSERT(pattern.astKind == AST::ASTKind::CONST_PATTERN || pattern.astKind == AST::ASTKind::VAR_OR_ENUM_PATTERN ||
        pattern.astKind == AST::ASTKind::ENUM_PATTERN);
    if (auto cp = DynamicCast<AST::ConstPattern>(&pattern)) {
        return GetConstPatternVal(*cp);
    } else {
        return Translator::GetEnumPatternID(GetRealEnumPattern(pattern));
    }
}

bool Translator::IsOptimizableTy(AST::ModalTy ty)
{
    return ty->IsInteger() || ty->IsRune();
}

bool Translator::IsOptimizableEnumTy(AST::ModalTy ty)
{
    CJC_ASSERT(ty->IsEnum());
    auto selectorKind = Cangjie::CHIR::GetSelectorType(*StaticCast<AST::EnumTy>(ty.Ty())->decl);
    if (selectorKind == Type::TypeKind::TYPE_BOOLEAN) {
        return false;
    }
    auto enumDecl = StaticCast<AST::EnumDecl>(AST::Ty::GetDeclOfTy(ty));
    CJC_NULLPTR_CHECK(enumDecl);
    if (enumDecl->hasEllipsis) {
        return false;
    }
    for (auto& ctor : enumDecl->constructors) {
        if (auto funcTy = DynamicCast<AST::FuncTy>(ctor->DataTy())) {
            CJC_ASSERT(!funcTy->paramTys.empty());
            if (!IsOptimizableTy(funcTy->paramTys[0])) {
                return false;
            }
        }
    }
    return true;
}

void Translator::TranslateMatchAsTable(const AST::MatchExpr& matchExpr, Ptr<Value> retVal)
{
    auto selectorTy = matchExpr.selector->GetTy();
    auto selectorVal = TranslateExprArg(*matchExpr.selector);
    SetSkipPrintWarning(*selectorVal);
    // Previously checked that selector ty is integer, char or enum.
    auto enumDecl = DynamicCast<AST::EnumDecl>(AST::Ty::GetDeclOfTy(selectorTy));
    if (!enumDecl) {
        // NOTE: selector's ty is Rune, UInt, Int.
        TranslateTrivialMatchAsTable(matchExpr, selectorVal, retVal, 0);
    } else if (!enumDecl->hasArguments || WithoutEnumSubPattern(matchExpr)) {
        // Note: selector'ty is enum, and no enumPattern with param.
        TranslateTrivialMatchAsTable(
            matchExpr, GetEnumIDValue(selectorTy, selectorVal), retVal, enumDecl->constructors.size());
    } else {
        // NOTE: at least one enumPattern has one param, and use enumId as selector for first switch.
        // Furthermore using at most first sub-pattern's value as second switch.
        // It will generate up to one level of nested switch table.
        TranslateEnumPatternMatchAsTable(matchExpr, selectorVal, retVal);
    }
}

void Translator::TranslateTrivialMatchAsTable(
    const AST::MatchExpr& match, Ptr<Value> selectorVal, Ptr<Value> retVal, size_t countOfPatterns)
{
    // NOTE: in current case, the pattern must be constant pattern or enum pattern without param(varOrEnum pattern).
    std::map<uint64_t, Block*> indexToBodies;
    auto baseBlock = currentBlock;
    auto endBlock = CreateBlock();
    endBlock->SetDebugLocation(TranslateLocation(match));
    Block* defaultBlock = endBlock;
    bool isStillReachable = true;
    ScopeContext context(*this);
    for (auto& curCase : match.matchCases) {
        context.ScopePlus();
        // These patterns have no incoming edge and their bindings are not lowered.
        // Sema has already diagnosed them; do not translate bodies using those bindings.
        if (!isStillReachable) {
            continue;
        }
        auto currentBody = TranslateMatchCaseBody(*curCase->exprOrDecls, retVal, endBlock);
        SetSkipDceWarning(*curCase, *currentBody);
        CJC_ASSERT(!curCase->patterns.empty());
        if (curCase->patterns[0]->astKind == AST::ASTKind::WILDCARD_PATTERN) {
            // Wildcard pattern in current case must exited on top level.
            // NOTE: only should to collect first visited wildcard pattern.
            defaultBlock = currentBody;
            defaultBlock->SetDebugLocation(TranslateLocation(*curCase->patterns[0]));
            isStillReachable = false;
            continue;
        }
        // Store pattern value to block relation.
        for (auto& pattern : curCase->patterns) {
            auto patternVal = GetJumpablePatternVal(*pattern);
            currentBody->SetDebugLocation(TranslateLocation(*pattern));
            if (auto [_, success] = indexToBodies.emplace(patternVal, currentBody); !success) {
                continue;
            }
            // Enum has limited number of patterns when all of them have been filled, rest cases are unreachable.
            // NOTE: do not check reachability for integer and char.
            if (indexToBodies.size() == countOfPatterns) {
                isStillReachable = false;
            }
        }
    }
    auto [indexes, blocks] = ConvertFromMapToVectors(indexToBodies);
    if (defaultBlock == endBlock) {
        // Keep exhaustive failure separate from case entries so unreachable-edge removal can discard it.
        defaultBlock = CreateUnreachableMatchDefaultBlock(builder, blockGroupStack.back());
    }
    currentBlock = baseBlock;
    Type* targetType;
    if (auto enumTy = DynamicCast<AST::EnumTy>(match.selector->DataTy())) {
        targetType = GetSelectorType(*enumTy);
    } else {
        targetType = builder.GetUInt64Ty();
    }
    auto castedVal =
        TypeCastOrBoxIfNeeded(*selectorVal, *targetType, selectorVal->GetDebugLocation(), false);
    const auto& loc = TranslateLocation(match);
    auto multiBranch =
        CreateAndAppendTerminator<MultiBranch>(loc, castedVal, defaultBlock, indexes, blocks, baseBlock);
    multiBranch->SetSourceExpr(SourceExpr::MATCH_EXPR);
    currentBlock = endBlock;
}

void Translator::TranslateEnumPatternMatchAsTable(const AST::MatchExpr& match, Ptr<Value> enumVal, Ptr<Value> retVal)
{
    auto baseBlock = currentBlock;
    auto endBlock = CreateBlock();
    endBlock->SetDebugLocation(TranslateLocation(match));
    auto firstDefaultBlock = endBlock;
    auto firstSelectorVal = GetEnumIDValue(match.selector->GetTy(), enumVal);
    EnumMatchInfo matchInfo;
    size_t wildcardIdx = match.matchCases.size();
    ScopeContext context(*this);
    for (size_t i = 0; i < match.matchCases.size(); ++i) {
        context.ScopePlus();
        auto& matchCase = *match.matchCases[i];
        CJC_ASSERT(!matchCase.patterns.empty());
        if (wildcardIdx != match.matchCases.size()) {
            continue; // All cases after wildcard pattern are unreachable pattern which do no need predecessor.
        } else if (matchCase.patterns[0]->astKind == AST::ASTKind::WILDCARD_PATTERN) {
            // Wildcard pattern in current case can only exited on top level.
            // NOTE: only should to collect first visited wildcard pattern.
            // The sub pattern may contains varPattern, translate when binding second level table.
            firstDefaultBlock = TranslateMatchCaseBody(*matchCase.exprOrDecls, retVal, endBlock);
            SetSkipDceWarning(matchCase, *firstDefaultBlock);
            firstDefaultBlock->SetDebugLocation(
                TranslateLocation(matchCase.patterns[0]->begin, matchCase.patterns[0]->end));
            wildcardIdx = i;
            continue;
        }
        // Store pattern value to block relation.
        for (auto& pattern : matchCase.patterns) {
            CollectEnumPatternInfo(*pattern, matchInfo, i);
        }
    }
    // Create branch to first level switch.
    auto [indexes, blocks] = ConvertFromMapToVectors(matchInfo.firstSwitchBlocks);
    if (firstDefaultBlock == endBlock) {
        // Payload failures must end this exhaustive match rather than re-enter a constructor's patterns.
        firstDefaultBlock = CreateUnreachableMatchDefaultBlock(builder, blockGroupStack.back());
    }
    auto firstMultiBranch =
        CreateAndAppendTerminator<MultiBranch>(firstSelectorVal, firstDefaultBlock, indexes, blocks, baseBlock);
    firstMultiBranch->SetSourceExpr(SourceExpr::MATCH_EXPR);

    // Create each second switch block.
    currentBlock = baseBlock;
    auto branchInfos = TranslateSecondLevelAsTable(matchInfo, enumVal, firstDefaultBlock, SourceExpr::MATCH_CASE);
    // Finally create goto from case's true block to caseBody block.
    for (size_t i = 0; i < match.matchCases.size(); ++i) {
        if (i >= wildcardIdx || branchInfos[i].empty()) {
            continue;
        }
        auto bodyBlock = TranslateMatchCaseBody(*match.matchCases[i]->exprOrDecls, retVal, endBlock);
        SetSkipDceWarning(*match.matchCases[i], *bodyBlock);
        for (auto& block : std::as_const(branchInfos[i])) {
            CreateAndAppendTerminator<GoTo>(bodyBlock, block);
        }
    }
    currentBlock = endBlock;
}

void Translator::CollectEnumPatternInfo(const AST::Pattern& pattern, EnumMatchInfo& info, size_t caseId)
{
    // When selector type is enum, the pattern must be varOrEnum or enum pattern.
    auto& enumPattern = GetRealEnumPattern(pattern);
    auto patternVal = GetEnumPatternID(enumPattern);
    // Collect block for second level switch table.
    // When enum pattern does not have sub-pattern, block is the case body block store as nullptr.
    // Otherwise create new block for each enum id only once.
    auto [blockIt, succ] = info.firstSwitchBlocks.emplace(patternVal, nullptr);
    if (succ) {
        const auto& loc = TranslateLocation(pattern);
        blockIt->second = CreateBlock();
        blockIt->second->SetDebugLocation(loc);
        blockIt->second->EnableAttr(Attribute::MATCH_PATTERN);
        blockIt->second->Set<MatchCaseId>(caseId);
    }
    SecondSwitchInfo switchInfo{enumPattern, caseId, TranslateLocation(pattern)};
    auto& secondSwitchMap = info.indexToBodies[patternVal];
    if (enumPattern.patterns.empty()) {
        info.innerDefaultInfos[patternVal].emplace_back(switchInfo);
        return;
    }
    auto& secondValPattern = *enumPattern.patterns[0];
    if (secondValPattern.astKind == AST::ASTKind::WILDCARD_PATTERN) {
        info.innerDefaultInfos[patternVal].emplace_back(switchInfo);
    } else if (auto found = info.innerDefaultInfos.find(patternVal);
               found != info.innerDefaultInfos.end() && enumPattern.patterns.size() != 1) {
        // If enum has more than one sub-patterns, and the wildcard pattern of second switch value is existed,
        // the current case should be added to the table of default matching case.
        info.innerDefaultInfos[patternVal].emplace_back(switchInfo);
    } else {
        CJC_ASSERT(secondValPattern.astKind == AST::ASTKind::CONST_PATTERN);
        auto secondVal = GetConstPatternVal(StaticCast<AST::ConstPattern>(secondValPattern));
        secondSwitchMap[secondVal].emplace_back(switchInfo);
    }
}

std::unordered_map<size_t, std::vector<Ptr<Block>>> Translator::TranslateSecondLevelAsTable(
    const EnumMatchInfo& info, Ptr<Value> enumVal, Ptr<Block> firstDefaultBlock, SourceExpr sourceExpr)
{
    std::unordered_map<size_t, std::vector<Ptr<Block>>> blockBranchInfos;
    /*
     * Enum lowering first switches on constructor id and may then switch on the first payload field. One source case
     * can be split across constructor groups. MatchCaseId groups those fragments; sourceExpr identifies whether a
     * table default stays within that case or enters the next source case.
     */
    // Create each second switch block.
    for (auto& [firstIdx, secondMap] : info.indexToBodies) {
        auto firstLevelBlock = info.firstSwitchBlocks.at(firstIdx);
        CJC_NULLPTR_CHECK(firstLevelBlock);
        firstLevelBlock->EnableAttr(Attribute::MATCH_PATTERN);
        auto found = info.innerDefaultInfos.find(firstIdx);
        std::optional<size_t> fallbackCaseId;
        if (found != info.innerDefaultInfos.end() && !found->second.empty()) {
            fallbackCaseId = found->second.front().caseId;
        }
        // When there is no default pattern on first sub-pattern, set default as previous default block.
        // When only found one and enum does not have sub-pattern, create direct goto.
        // Otherwise generate all collected patterns for other enum sub-patterns.
        Block* secondDefaultBlock;
        if (found == info.innerDefaultInfos.end()) {
            secondDefaultBlock = firstDefaultBlock;
        } else if (!found->second.empty() && found->second[0].ep.patterns.empty()) {
            blockBranchInfos[found->second[0].caseId].emplace_back(firstLevelBlock);
        } else {
            // When 'secondMap' is emtpy, second selector is wildcard,
            // we need pass 'firstLevelBlock' as start block of second table detail.
            secondDefaultBlock = secondMap.empty() ? firstLevelBlock : CreateBlock();
            TranslateSecondLevelTable(
                firstDefaultBlock, secondDefaultBlock, enumVal, found->second, blockBranchInfos, sourceExpr,
                fallbackCaseId);
        }
        if (secondMap.empty()) {
            continue;
        }
        currentBlock = firstLevelBlock;
        CJC_ASSERT(!secondMap.empty() && !secondMap.begin()->second.empty());
        auto& enumPattern = secondMap.begin()->second.front().ep;
        CJC_ASSERT(!enumPattern.patterns.empty());
        auto& firstPattern = *enumPattern.patterns[0];
        PrintDebugMessage(opts.chirDebugOptimizer, enumPattern);
        CJC_ASSERT(firstPattern.GetTy()->IsInteger() || firstPattern.GetTy()->IsRune());
        auto enumValueTuple = CastEnumValueToConstructorTupleType(enumVal, enumPattern);
        auto selectorTy = GetFieldOfType(*enumValueTuple->GetType()->StripAllRefs(), 1, builder);
        CJC_NULLPTR_CHECK(selectorTy);
        auto secondSelectVar =
            CreateAndAppendExpression<Field>(selectorTy, enumValueTuple, std::vector<uint64_t>{1}, currentBlock)
                ->GetResult();
        std::vector<uint64_t> indexes;
        std::vector<Block*> blocks;
        for (auto& [index, infos] : secondMap) {
            indexes.emplace_back(index);
            auto block = CreateBlock();
            blocks.emplace_back(block);
            TranslateSecondLevelTable(
                secondDefaultBlock, block, enumVal, infos, blockBranchInfos, sourceExpr, fallbackCaseId);
        }
        currentBlock = firstLevelBlock;
        auto tableSourceExpr = fallbackCaseId == firstLevelBlock->Get<MatchCaseId>()
            ? SourceExpr::MATCH_EXPR : sourceExpr;
        auto multiBranch = CreateAndAppendTerminator<MultiBranch>(
            TypeCastOrBoxIfNeeded(
                *secondSelectVar, *builder.GetUInt64Ty(), secondSelectVar->GetDebugLocation(), false),
            secondDefaultBlock, indexes, blocks, firstLevelBlock);
        multiBranch->SetSourceExpr(tableSourceExpr);
        multiBranch->EnableAttr(Attribute::MATCH_PATTERN);
    }
    return blockBranchInfos;
}

void Translator::TranslateSecondLevelTable(Ptr<Block> endBlock, const Ptr<Block> tableBlock, const Ptr<Value> enumVal,
    const std::vector<SecondSwitchInfo>& infos, std::unordered_map<size_t, std::vector<Ptr<Block>>>& blockBranchInfos,
    SourceExpr sourceExpr, std::optional<size_t> fallbackCaseId)
{
    currentBlock = tableBlock;
    bool hasGotoBase = false;
    CJC_ASSERT(!infos.empty());
    CJC_ASSERT(!infos[0].ep.patterns.empty());
    bool isWildcardPattern = infos[0].ep.patterns[0]->astKind == AST::ASTKind::WILDCARD_PATTERN;
    for (size_t idx = 0; idx < infos.size(); ++idx) {
        const auto& current = infos[idx];
        currentBlock->SetDebugLocation(current.loc);
        currentBlock->EnableAttr(Attribute::MATCH_PATTERN);
        currentBlock->Set<MatchCaseId>(current.caseId);
        auto nextCaseId = idx + 1 < infos.size() ? std::optional<size_t>{infos[idx + 1].caseId} : fallbackCaseId;
        auto patternSourceExpr = nextCaseId == current.caseId ? SourceExpr::MATCH_EXPR : sourceExpr;
        // When sub-pattern size is exactly 1, 'tableBlock' should be considered as 'trueBlock'.
        // NOTE: the 'tableBlock' can only be used as 'trueBlock' once.
        auto trueBlock = !hasGotoBase && current.ep.patterns.size() == 1 ? tableBlock.get() : CreateBlock();
        hasGotoBase = hasGotoBase || current.ep.patterns.size() == 1;
        Block* falseBlock = idx + 1 == infos.size() ? endBlock.get() : CreateBlock();
        std::queue<std::pair<Ptr<const AST::Pattern>, Ptr<Value>>> queue;
        // When first pattern is wildcard and current pattern is not, we need to check from first sub-pattern,
        // otherwise only need to start from second sub-pattern.
        size_t start = isWildcardPattern && current.ep.patterns[0]->astKind != AST::ASTKind::WILDCARD_PATTERN ? 0 : 1;
        for (size_t i = start; i < current.ep.patterns.size(); ++i) {
            auto enumValueTuple = CastEnumValueToConstructorTupleType(enumVal, current.ep);
            auto elementTy = GetFieldOfType(*enumValueTuple->GetType()->StripAllRefs(), 1 + i, builder);
            CJC_NULLPTR_CHECK(elementTy);
            auto elementVal =
                CreateAndAppendExpression<Field>(elementTy, enumValueTuple, std::vector<uint64_t>{1 + i}, currentBlock)
                    ->GetResult();
            // 1 + i: plus enum ctor id
            queue.emplace(std::make_pair(current.ep.patterns[i].get(), elementVal));
        }
        auto newBlock = CreateBlock();
        while (!queue.empty()) {
            const DebugLocation& originLoc =
                TranslateLocation(current.ep.ctxExpr->begin, current.ep.ctxExpr->end);
            // Typecast of varPattern must be generated at the real trueBlock.
            auto cond = DispatchingPattern(queue, {trueBlock, newBlock}, originLoc);
            if (cond) {
                auto nextBlock = queue.empty() ? trueBlock : newBlock;
                CreateWrappedBranch(patternSourceExpr, cond, nextBlock, falseBlock, currentBlock);
                currentBlock = nextBlock;
            } else if (queue.empty()) {
                CreateAndAppendTerminator<GoTo>(trueBlock, currentBlock);
            }
            if (cond && !queue.empty()) {
                newBlock = CreateBlock();
            }
        }
        newBlock->RemoveSelfFromBlockGroup();
        // Create 'GOTO' for trueBlock at callee for correct binding of varPattern.
        blockBranchInfos[current.caseId].emplace_back(trueBlock);
        if (idx + 1 < infos.size()) {
            currentBlock = falseBlock;
        }
    }
}
