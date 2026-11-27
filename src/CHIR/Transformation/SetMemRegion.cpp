// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/SetMemRegion.h"

#include "cangjie/CHIR/IR/Annotation.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Value/Value.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"

using namespace Cangjie;
using namespace Cangjie::CHIR;

namespace {
std::vector<BlockGroup*> GetAllBlockGroups(const Lambda& start, BlockGroup& end)
{
    std::vector<BlockGroup*> res;
    auto current = start.GetBody();
    while (current != &end) {
        res.emplace_back(current);
        if (current->GetOwnerFunc()) {
            break;
        }
        current = current->GetOwnerExpression()->GetParentBlockGroup()->GetFuncOrLambdaBody();
    }
    res.emplace_back(&end);
    return res;
}

bool IsInExclave(const Expression& expr)
{
    auto blockGroup = expr.GetParentBlockGroup();
    CJC_NULLPTR_CHECK(blockGroup);
    auto owner = blockGroup->GetOwnerExpression();
    if (owner == nullptr) {
        auto func = blockGroup->GetOwnerFunc();
        return func != nullptr && func->TestAttr(Attribute::EXCLAVE);
    }
    if (auto lambda = DynamicCast<Lambda*>(owner)) {
        // An exclave belongs to its innermost function, not to functions nested inside it.
        return lambda->TestAttr(Attribute::EXCLAVE);
    }
    if (Cangjie::Is<Exclave>(owner)) {
        return true;
    }
    return IsInExclave(*owner);
}

bool IsReturnStore(const Store& store)
{
    auto location = DynamicCast<LocalVar>(store.GetLocation());
    return location && location->IsRetValue();
}

std::vector<Expression*> FindReturnConversionChainBeforeExit(const Block& block)
{
    auto expressions = block.GetExpressions();
    for (auto it = expressions.rbegin(); it != expressions.rend(); ++it) {
        if (auto store = DynamicCast<Store>(*it); store && IsReturnStore(*store)) {
            return FindMovableReturnConversionChain(*store);
        }
    }
    return {};
}

// A tail-valued branch can store its result in a temporary that the join only forwards to Exit.
void ForwardBranchReturnBoxes(CHIRBuilder& builder, Expression& exit)
{
    auto block = exit.GetParentBlock();
    auto expressions = block->GetNonTerminatorExpressions();
    constexpr size_t forwardingExprCount = 2;
    if (block->IsEntry() || expressions.size() != forwardingExprCount || block->GetPredecessors().empty()) {
        return;
    }
    auto load = DynamicCast<Load>(expressions.front());
    auto retStore = DynamicCast<Store>(expressions.back());
    if (!load || !retStore || !IsReturnStore(*retStore) || retStore->GetValue() != load->GetResult()) {
        return;
    }
    auto slot = DynamicCast<LocalVar>(load->GetLocation());
    if (!slot || slot->IsRetValue() || !Is<Allocate>(slot->GetExpr())) {
        return;
    }
    for (auto user : slot->GetUsers()) {
        if (user != load) {
            auto store = DynamicCast<Store>(user);
            if (!store || store->GetLocation() != slot) {
                return;
            }
        }
    }
    for (auto predecessor : block->GetPredecessors()) {
        auto jump = predecessor->GetTerminator();
        auto incoming = predecessor->GetNonTerminatorExpressions();
        if (!Is<GoTo>(jump) || incoming.empty()) {
            continue;
        }
        auto store = DynamicCast<Store>(incoming.back());
        if (!store || store->GetLocation() != slot || store->GetValue()->GetType() != load->GetResult()->GetType() ||
            FindMovableReturnConversionChain(*store).empty()) {
            continue;
        }
        store->ReplaceOperand(slot, retStore->GetLocation());
        auto branchExit = builder.CreateTerminator<Exit>(exit.GetDebugLocation(), predecessor);
        branchExit->Set<SkipCheck>(exit.Get<SkipCheck>());
        jump->ReplaceWith(*branchExit);
    }
    if (block->GetPredecessors().empty()) {
        block->RemoveSelfFromBlockGroup();
    }
}

bool IsReturnConversion(const Expression& expr)
{
    auto block = expr.GetParentBlock();
    if (!Is<Exit>(block->GetTerminator())) {
        return false;
    }
    auto boxing = FindReturnConversionChainBeforeExit(*block);
    return std::find(boxing.begin(), boxing.end(), &expr) != boxing.end();
}

// Snapshot runtime-sized value payloads before EndRegion; their SSA representation may be a region pointer.
void PreserveReturnConversionInput(CHIRBuilder& builder, const std::vector<Expression*>& chain,
    Expression& startRegion, Expression& endRegion)
{
    if (chain.empty()) {
        return;
    }
    auto first = chain.back();
    auto input = GetReturnConversionInput(*first);
    auto type = input->GetType();
    if (!type->IsLocalRegion(builder) || !type->IsValueType() ||
        !type->IsGenericRelated() || type->IsGeneric()) {
        return;
    }
    auto block = endRegion.GetParentBlock();
    // Allocate the snapshot in the caller's region, before opening this function's region.
    auto slot = builder.CreateExpression<Allocate>(
        builder.GetType<RefType>(type), type, startRegion.GetParentBlock());
    slot->MoveBefore(&startRegion);
    auto save = builder.CreateExpression<Store>(builder.GetUnitTy(), input, slot->GetResult(), block);
    save->MoveBefore(&endRegion);
    auto load = builder.CreateExpression<Load>(type, slot->GetResult(), block);
    load->MoveAfter(&endRegion);
    first->ReplaceOperand(input, load->GetResult());
}

bool AllReturnValuesInExclave(const LocalVar& result)
{
    if (!result.IsRetValue()) {
        return false;
    }
    for (auto user : result.GetUsers()) {
        auto store = Cangjie::DynamicCast<Store*>(user);
        if (store == nullptr || store->GetLocation() != &result) {
            continue;
        }
        // Nothing-typed stores sit on unreachable paths after Exclave/Return/Throw
        // (themselves typed Nothing). They are not real return values of the enum.
        if (store->GetValue()->GetType()->IsNothing()) {
            continue;
        }
        if (!IsInExclave(*store)) {
            return false;
        }
    }
    return true;
}

std::pair<std::vector<Parameter*>, Type*> GetParamValAndRetType(const Expression& expr)
{
    std::vector<Parameter*> params;
    Type* retType = nullptr;
    if (auto apply = DynamicCast<const ApplyBase*>(&expr)) {
        auto f = apply->GetCallee();
        if (auto func = DynamicCast<Function*>(f)) {
            if (auto generic = func->GetGenericDecl()) {
                func = generic;
            }
            params = func->GetParams();
            retType = func->GetReturnType();
        } else if (auto localVar = DynamicCast<LocalVar*>(f)) {
            if (auto lambda = DynamicCast<Lambda*>(localVar->GetExpr())) {
                if (auto generic = lambda->GetGenericDecl()) {
                    lambda = generic;
                }
                params = lambda->GetParams();
                retType = lambda->GetReturnType();
            }
        }
    } else if (auto invoke = DynamicCast<const DynamicDispatch*>(&expr)) {
        auto callee = StaticCast<Function*>(invoke->GetCallee());
        if (auto generic = callee->GetGenericDecl()) {
            callee = generic;
        }
        params = callee->GetParams();
        retType = callee->GetReturnType();
    }
    return {params, retType};
}

bool CalleeParamOrReturnTypeHasNonCopyable(const Expression& expr, CHIRBuilder& builder)
{
    auto [params, retType] = GetParamValAndRetType(expr);
    if (retType == nullptr) {
        return false;
    }
    for (auto param : params) {
        if (param->GetType()->StripAllRefs()->IsMustLocalRegion(builder)) {
            return true;
        }
        if (param->GetType()->StripAllRefs()->IsMaybeLocalRegion(builder) && param->GetParamDftValFunc() != nullptr) {
            return true;
        }
    }
    if (retType->StripAllRefs()->IsLocalRegion(builder)) {
        return true;
    }
    return false;
}
} // namespace

SetMemRegion::SetMemRegion(CHIRBuilder& builder)
    : builder(builder)
{
}

SetMemRegion::~SetMemRegion()
{
}

void SetMemRegion::RunOnPackage(const Package& package)
{
    for (auto& func : package.GetGlobalFuncsWithBody()) {
        RunOnFunc(*func);
    }
}

std::unordered_set<BlockGroup*> SetMemRegion::CollectFunctionRegionBlockGroup(const Function& func) const
{
    std::unordered_set<BlockGroup*> scopeNeedsRegion;
    std::unordered_set<BlockGroup*> exclaveBodies;
    if (func.TestAttr(Attribute::EXCLAVE)) {
        exclaveBodies.emplace(func.GetBody());
    }
    Visitor::Visit(*func.GetBody(), [this, &scopeNeedsRegion, &exclaveBodies](Expression& expr) -> VisitResult {
        // Skip allocations in this function's exclave, but still visit nested functions.
        // Lambdas need their own region analysis even when declared inside an exclave.
        if (!Is<Lambda>(expr) && IsInExclave(expr)) {
            return VisitResult::CONTINUE;
        }
        if (Is<FuncCall>(expr)) {
            // 1. function call where the callee return type does not implement `Copyable` and has mode
            // `local!` or `local?`
            if (expr.GetResult()->GetType()->StripAllRefs()->IsLocalRegion(builder)) {
                auto body = expr.GetFuncOrLambdaBody();
                CJC_NULLPTR_CHECK(body);
                scopeNeedsRegion.emplace(body);
                return VisitResult::CONTINUE;
            }
            // 2. constructor call where the `this` argument type does not implement `Copyable` and
            // has mode `local!` or `local?` (covers both `Apply` and its `TryApply` form)
            if (auto apply = DynamicCast<ApplyBase*>(&expr)) {
                if (auto func = DynamicCast<Function*>(apply->GetCallee());
                    func && func->IsConstructor() && func->GetParentCustomTypeDef() != nullptr) {
                    auto thisType = func->GetParam(0)->GetType()->StripAllRefs();
                    if (thisType->IsLocalRegion(builder)) {
                        auto body = expr.GetFuncOrLambdaBody();
                        CJC_NULLPTR_CHECK(body);
                        scopeNeedsRegion.emplace(body);
                        return VisitResult::CONTINUE;
                    }
                }
            }
            // 3. func call whose callee declaration (follow genericDecl when present) has a Parameter that
            // is `local!`, or `local?` with a default value, or whose return type IsLocalRegion — even if
            // the call-site instantiation is Copyable (e.g. T @local? instantiated to Int64)
            if (CalleeParamOrReturnTypeHasNonCopyable(expr, builder)) {
                auto body = expr.GetFuncOrLambdaBody();
                CJC_NULLPTR_CHECK(body);
                scopeNeedsRegion.emplace(body);
                return VisitResult::CONTINUE;
            }
        } else if (auto lambda = DynamicCast<Lambda*>(&expr)) {
            if (lambda->TestAttr(Attribute::EXCLAVE)) {
                exclaveBodies.emplace(lambda->GetBody());
            }
            // 4. lambda where the captured variables are not `Copyable` and have mode `local!` or `local?`
            for (auto var : lambda->GetCapturedVariables()) {
                if (var->GetType()->StripAllRefs()->IsLocalRegion(builder)) {
                    auto varBody = var->GetFuncOrLambdaBody();
                    CJC_NULLPTR_CHECK(varBody);
                    for (auto blockGroup : GetAllBlockGroups(*lambda, *varBody)) {
                        scopeNeedsRegion.emplace(blockGroup);
                    }
                }
            }
            // 5. lambda where the function type is `local!` or `local?`.
            // Although a lambda's type cannot be `local!`, still use IsLocalRegion here.
            if (lambda->GetFuncType()->IsLocalRegion(builder) && !IsInExclave(expr)) {
                auto body = expr.GetResult()->GetFuncOrLambdaBody();
                CJC_NULLPTR_CHECK(body);
                scopeNeedsRegion.emplace(body);
            }
        } else if (Is<AllocateBase>(expr) || Is<Tuple>(expr)) {
            // 6. allocate (Allocate or Tuple expression) a non-trivial enum whose type has mode `local!` or `local?`
            auto resultType = expr.GetResult()->GetType()->StripAllRefs();
            if (resultType->IsLocalRegion(builder) && resultType->IsEnum() &&
                !StaticCast<EnumType*>(resultType)->GetEnumDef()->IsAllCtorsTrivial() &&
                !AllReturnValuesInExclave(*expr.GetResult()) &&
                !(Is<Tuple>(expr) && StaticCast<EnumType*>(resultType)->IsOption() && IsReturnConversion(expr))) {
                auto body = expr.GetFuncOrLambdaBody();
                CJC_NULLPTR_CHECK(body);
                scopeNeedsRegion.emplace(body);
            }
        } else if (auto box = DynamicCast<Box>(&expr)) {
            // The box's own type selects its storage, before any widening to a maybe-local interface.
            // Nothing boxes are unreachable placeholders and do not allocate.
            if (!box->GetSourceType()->StripAllRefs()->IsNothing() &&
                box->GetTargetType()->StripAllRefs()->IsLocalRegion(builder) &&
                !IsReturnConversion(*box)) {
                auto body = expr.GetFuncOrLambdaBody();
                CJC_NULLPTR_CHECK(body);
                scopeNeedsRegion.emplace(body);
            }
        } else if (Is<Constant>(expr)) {
            // 7. a literal whose type does not implement `Copyable` and has mode `local!`.
            if (expr.GetResult()->GetType()->StripAllRefs()->IsMustLocalRegion(builder)) {
                auto body = expr.GetFuncOrLambdaBody();
                CJC_NULLPTR_CHECK(body);
                scopeNeedsRegion.emplace(body);
            }
        }
        return VisitResult::CONTINUE;
    });
    // Nested calls and captured-variable chains can request a region for an exclave body.
    // Remove these bodies only after visiting all lambdas, preserving regions in their nested functions.
    for (auto body : exclaveBodies) {
        scopeNeedsRegion.erase(body);
    }
    return scopeNeedsRegion;
}

void SetMemRegion::RunOnFunc(Function& func)
{
    // Wrappers created by WrapVirtualFunc and WrapMutFunc only box/unbox and forward. Do not
    // collect regions for them: a local Apply result (e.g. Array @local?) would otherwise open a
    // region here, and EndRegion would reclaim the reference-backed payload before the Box is
    // returned to the caller. FlattenExclave still runs, because a wrapper copies the raw
    // method's attributes and so may carry EXCLAVE, which this pass must always clear.
    if (func.Get<WrappedRawMethod>() == nullptr) {
        std::vector<Expression*> exits;
        Visitor::Visit(*func.GetBody(), [&exits](Expression& expr) {
            if (Is<Exit>(expr)) {
                exits.emplace_back(&expr);
            }
            return VisitResult::CONTINUE;
        });
        for (auto exit : exits) {
            ForwardBranchReturnBoxes(builder, *exit);
        }
        SetRegions(CollectFunctionRegionBlockGroup(func));
    }
    FlattenExclave(func);
}

void SetMemRegion::SetRegions(const std::unordered_set<BlockGroup*>& bgsNeedRegion)
{
    if (bgsNeedRegion.empty()) {
        return;
    }
    for (auto bg : bgsNeedRegion) {
        // 1. set start region
        auto entryBlock = bg->GetEntryBlock();
        auto startRegion = builder.CreateExpression<StartRegion>(builder.GetUnitTy(), entryBlock);
        entryBlock->InsertExprIntoHead(*startRegion);

        // 2. set end region
        Visitor::Visit(*bg, [this, startRegion](Expression& expr) -> VisitResult {
            // don't visit nested lambdas
            // we will visit lambda's body later because `bgsNeedRegion` contains it
            if (Is<Lambda>(expr)) {
                return VisitResult::SKIP;
            } else if (Is<Exit>(expr) || Is<Exclave>(expr)) {
                auto parentBlock = expr.GetParentBlock();
                auto endRegion = builder.CreateExpression<EndRegion>(builder.GetUnitTy(), parentBlock);
                endRegion->MoveBefore(&expr);
                if (Is<Exit>(expr)) {
                    // Finish the return conversion in the caller's region.
                    auto boxing = FindReturnConversionChainBeforeExit(*parentBlock);
                    PreserveReturnConversionInput(builder, boxing, *startRegion, *endRegion);
                    for (auto it = boxing.rbegin(); it != boxing.rend(); ++it) {
                        (*it)->MoveBefore(&expr);
                    }
                }
                if (Is<Exclave>(expr)) {
                    return VisitResult::SKIP;
                }
            }
            return VisitResult::CONTINUE;
        });
    }
}

void SetMemRegion::FlattenExclave(Function& func)
{
    auto preVisit = []([[maybe_unused]] Expression& e) -> VisitResult {
        return VisitResult::CONTINUE;
    };
    auto postVisit = [this](Expression& e) -> VisitResult {
        if (auto lambda = DynamicCast<Lambda*>(&e)) {
            lambda->DisableAttr(Attribute::EXCLAVE);
            return VisitResult::CONTINUE;
        }
        if (!Is<Exclave>(e)) {
            return VisitResult::CONTINUE;
        }
        auto exclave = StaticCast<Exclave*>(&e);
        // 1. move the sub blocks to the parent block group
        auto outerBG = exclave->GetParentBlockGroup();
        auto subEntryBlock = exclave->GetBody()->GetEntryBlock();
        for (auto subBlock : exclave->GetBody()->GetBlocks()) {
            subBlock->MoveTo(*outerBG);
        }
        // 2. replace the exclave terminator with a goto to the sub entry block
        auto parentBlock = exclave->GetParentBlock();
        auto gotoExpr = builder.CreateTerminator<GoTo>(subEntryBlock, parentBlock);
        exclave->ReplaceWith(*gotoExpr);
        return VisitResult::CONTINUE;
    };
    Visitor::Visit(*func.GetBody(), preVisit, postVisit);
    func.DisableAttr(Attribute::EXCLAVE);
}
