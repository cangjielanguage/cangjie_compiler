// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "TypeCheckerImpl.h"

#include "Diags.h"
#include "JoinAndMeet.h"
#include "TypeCheckUtil.h"

using namespace Cangjie;
using namespace Sema;
using namespace TypeCheckUtil;

bool TypeChecker::TypeCheckerImpl::ChkTupleLit(ASTContext& ctx, ModalTy target, TupleLit& tl)
{
    if (target->IsAny()) {
        tl.SetTy(Synthesize({ctx, SynPos::EXPR_ARG}, &tl));
        ReplaceIdealTy(tl);
        return tl.GetTy().IsCorrect();
    }
    ModalTy targetTy = UnboxOptionType(target);
    if (!Ty::IsTyCorrect(targetTy) || !targetTy->IsTuple()) {
        DiagMismatchedTypesWithFoundTy(diag, tl, targetTy->String(), "Tuple");
        tl.SetTy(TypeManager::GetNonNullTy(tl.GetTy()));
        return false;
    }
    auto tupleTy = StaticCast<TupleTy>(targetTy.Ty());
    auto typeArgs = tupleTy->typeArgs;
    if (typeArgs.size() != tl.children.size()) {
        tl.SetTy(Synthesize({ctx, SynPos::EXPR_ARG}, &tl));
        ReplaceIdealTy(tl);
        DiagMismatchedTypes(diag, tl, targetTy);
        return false;
    }
    // If the size of target elemTys and elements are equal, check one by one.
    for (size_t i = 0; i < typeArgs.size(); ++i) {
        CJC_NULLPTR_CHECK(tl.children[i]);
        // apply modal to each element type
        auto itarget = typeArgs[i].With(target.Mode());
        if (!Check(ctx, itarget, tl.children[i].get())) {
            if (Ty::IsTyCorrect(itarget) && tl.children[i]->GetTy().IsCorrect()) {
                DiagMismatchedTypes(diag, *tl.children[i], itarget);
            }
            tl.SetTy(Synthesize({ctx, SynPos::EXPR_ARG}, &tl));
            ReplaceIdealTy(tl);
            return false;
        }
    }
    // Keep the target element types for implicit boxing and restore the outer mode after unboxing Option.
    // CheckLiteralMode rejects external @local! elements in non-Copyable elements of a @local! tuple.
    return CheckLiteralMode(ctx, tl, targetTy.With(target.Mode()));
}

ModalTy TypeChecker::TypeCheckerImpl::SynTupleLit(ASTContext& ctx, TupleLit& tl)
{
    std::vector<DataTy> elemTy;
    std::set<ModalTy> tys;
    std::vector<Ptr<Expr>> literals;
    // Synthesize the type of each element.
    for (auto& it : tl.children) {
        if (!it->GetTy().IsCorrect()) {
            Synthesize({ctx, SynPos::EXPR_ARG}, it.get());
        }
        // Keep ideal literal types pending for tuple elements in the body of a generic-call lambda
        // argument, so the tuple result stays (IDEAL, ...) and the generic type argument can be
        // unified against the expected type (e.g. `TypeTest({ => (0, 0) })` expecting `() -> (Int32, Int32)`).
        if (ctx.inFuncArgLambdaBody == 0) {
            ReplaceIdealTy(*it);
        }
        auto ty = it->GetTy();
        auto lit = DynamicCast<LitConstExpr>(&UnwrapParenExpr(*it));
        if (ty.IsCorrect() && ty.Mode().local == Mode::NOT && lit) {
            // Primitive literals can adopt any mode and do not constrain tuple mode inference.
            literals.emplace_back(it.get());
            continue;
        }
        tys.emplace(ty);
    }
    auto mode = JoinAndMeet::JoinMode(typeManager, tys);
    if (!literals.empty() && mode.local == Mode::IDEAL) {
        mode.local = Mode::NOT;
    }
    for (auto literal : literals) {
        if (!Check(ctx, literal->GetTy().With(mode), literal)) {
            tl.SetTy({TypeManager::GetInvalidTy()});
            return tl.GetTy();
        }
    }
    for (auto& it : tl.children) {
        elemTy.emplace_back(it->DataTy());
    }
    InferLiteralMode(ctx, tl, {typeManager.GetTupleTy(elemTy), mode});
    return tl.GetTy();
}
