// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the Desugar functions used after instantiation step.
 */

#include <memory>
#include <utility>
#include <vector>

#include "AutoBoxing.h"
#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"
#include "UsedDeclMarker.h"

#include "cangjie/AST/Clone.h"
#include "cangjie/AST/Create.h"
#include "cangjie/AST/Types.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/AST/Walker.h"
#include "cangjie/Basic/Match.h"
#include "cangjie/Frontend/CompilerInstance.h"
#include "cangjie/Modules/ImportManager.h"
#include "cangjie/Sema/TypeManager.h"
#include "cangjie/Utils/CheckUtils.h"
#include "cangjie/Utils/ConstantsUtils.h"
#include "cangjie/Utils/Utils.h"

using namespace Cangjie;
using namespace AST;
using namespace Meta;
using namespace TypeCheckUtil;

// Perform desugar after generic instantiation.
void TypeChecker::PerformDesugarAfterInstantiation(ASTContext& ctx, Package& pkg) const
{
    impl->PerformDesugarAfterInstantiation(ctx, pkg);
}

namespace {
void UpdateDeclAttributes(Package& pkg, bool exportForTest)
{
    Walker(&pkg, [&exportForTest](auto node) {
        if (auto vd = DynamicCast<VarDecl*>(node); vd && vd->initializer) {
            vd->EnableAttr(Attribute::DEFAULT);
        }
        if (exportForTest) {
            if (auto fd = DynamicCast<FuncDecl*>(node); fd && !fd->TestAttr(Attribute::PRIVATE)) {
                auto isExtend = Is<ExtendDecl>(fd->outerDecl);
                auto isForeignFunc = IsExternalForeign(*fd);
                if (!isExtend && !isForeignFunc) {
                    return VisitAction::WALK_CHILDREN;
                }
                // Skip declarations added by the compiler because they wouldn't be accessible in tests anyway
                if (isExtend && fd->outerDecl->TestAttr(Attribute::COMPILER_ADD)) {
                    return VisitAction::WALK_CHILDREN;
                }
                fd->linkage = Linkage::EXTERNAL;
                if (fd->propDecl) {
                    fd->propDecl->linkage = Linkage::EXTERNAL;
                }
                if (isExtend) {
                    fd->outerDecl->EnableAttr(Attribute::FOR_TEST);
                } else {
                    fd->EnableAttr(Attribute::FOR_TEST);
                }
            }
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
}

/**
 * For compiled with the `--coverage` option,
 * Clear line info for:
 *   - Compiler add by generic instantiation.
 */
void ClearLineInfoAfterSema(Package& pkg)
{
    std::function<VisitAction(Ptr<Node>)> clearGenericInst = [](Ptr<Node> node) -> VisitAction {
        node->begin.line = 0;
        node->begin.column = 0;
        node->begin.Mark(PositionStatus::IGNORE);
        return VisitAction::WALK_CHILDREN;
    };
    for (auto& decl : pkg.genericInstantiatedDecls) {
        Walker(decl, clearGenericInst).Walk();
    }
}

} // namespace

void TypeChecker::TypeCheckerImpl::PerformDesugarAfterInstantiation([[maybe_unused]] ASTContext& ctx, Package& pkg)
{
    if (pkg.files.empty()) {
        return;
    }
    PerformRecursiveTypesElimination();
    UpdateDeclAttributes(pkg, ci->invocation.globalOptions.exportForTest);
    if (ci->invocation.globalOptions.enableCoverage) {
        ClearLineInfoAfterSema(pkg);
    }
    // Import marking runs for every build mode, after generic instantiation has materialized the
    // referenced imported members. It keeps the layout/dispatch members and the implicit runtime
    // dependencies, and prunes the imported declarations that are still unused before mangling and
    // CHIR; incremental builds skip instantiation but still need this full marking.
    UsedDeclMarker(ci->invocation.globalOptions, importManager, typeManager).MarkUsedPackageInFile(pkg);
}

bool AutoBoxing::NeedBoxOption(ModalTy child, ModalTy target)
{
    if (child == target) {
        return false;
    }
    if (Ty::IsInitialTy(child.Ty()) || Ty::IsInitialTy(target.Ty()) ||
        child->kind == TypeKind::TYPE_NOTHING || target->kind != TypeKind::TYPE_ENUM) {
        return false;
    }
    auto enumTy = StaticCast<EnumTy>(target.Ty());
    if (enumTy->declPtr->fullPackageName != CORE_PACKAGE_NAME || enumTy->declPtr->identifier != STD_LIB_OPTION) {
        return false;
    }
    auto lCnt = CountOptionNestedLevel(child.Ty());
    auto rCnt = CountOptionNestedLevel(target.Ty());
    // Already enough Option nesting (e.g. recursive TryOptionBox into typeArgs[0]).
    if (lCnt > rCnt) {
        return false;
    }
    // Same nesting with only modal difference: adapt mode, do not wrap another Some.
    if (lCnt == rCnt &&
        typeManager.CheckTypeCompatibility(
            child.With(target.Mode()), target, false, target->IsGeneric()) != TypeCompatibility::INCOMPATIBLE) {
        return false;
    }
    if (typeManager.CheckTypeCompatibility(child, target, false, target->IsGeneric()) !=
        TypeCompatibility::INCOMPATIBLE) {
        return false;
    }
    // If type contains generic ty, current is node inside @Java class. Otherwise, incompatible types need to be boxed.
    if (lCnt == rCnt && child->HasGeneric()) {
        return false;
    }
    return true;
}

// Option Box happens twice before and after instantiation, and must before extend box.
void AutoBoxing::TryOptionBox(ModalTy target, Expr& expr)
{
    CJC_ASSERT(target && target->kind == TypeKind::TYPE_ENUM);
    auto& enumTy = StaticCast<EnumTy>(*target);
    if (expr.GetTy() && !enumTy.typeArgs.empty() && NeedBoxOption(expr.GetTy(), enumTy.typeArgs[0])) {
        // Nested Option keeps the same modal as the outer target (e.g. ??T @local!).
        TryOptionBox(enumTy.typeArgs[0].With(target.Mode()), expr);
    }
    // Keep the source modal until CHIR chooses where to box the interface payload.
    if (expr.GetTy().IsCorrect() &&
        !(Is<InterfaceTy>(enumTy.TyArg(0)) && (expr.GetTy()->IsStruct() || typeManager.IsCopyType(expr.DataTy())))) {
        expr.SetTy(expr.GetTy().With(target.Mode()));
        if (expr.desugarExpr) {
            expr.desugarExpr->SetTy(expr.GetTy());
        }
    }
    auto ed = enumTy.decl;
    Ptr<FuncDecl> optionDecl = nullptr;
    for (auto& it : ed->constructors) {
        if (it->identifier == OPTION_VALUE_CTOR) {
            optionDecl = StaticCast<FuncDecl*>(it.get());
            break;
        }
    }
    if (optionDecl == nullptr) {
        return;
    }

    auto baseFunc = CreateRefExpr(OPTION_VALUE_CTOR);
    baseFunc->EnableAttr(Attribute::IMPLICIT_ADD);
    baseFunc->ref.target = optionDecl;
    baseFunc->SetTy(typeManager.GetInstantiatedTy(optionDecl->GetTy(), GenerateTypeMapping(*ed, enumTy.TyArgs())));

    std::vector<OwnedPtr<FuncArg>> arg;
    if (expr.desugarExpr) {
        arg.emplace_back(CreateFuncArg(std::move(expr.desugarExpr)));
    } else {
        arg.emplace_back(CreateFuncArg(ASTCloner::Clone(Ptr(&expr))));
    }

    auto ce = CreateCallExpr(std::move(baseFunc), std::move(arg));
    ce->callKind = AST::CallKind::CALL_DECLARED_FUNCTION;
    ce->SetTy(target);
    ce->resolvedFunction = optionDecl;
    if (expr.astKind == ASTKind::BLOCK) {
        // For correct deserialization, we need to keep type of block.
        auto b = MakeOwnedNode<Block>();
        b->SetTy(ce->GetTy());
        b->body.emplace_back(std::move(ce));
        expr.desugarExpr = std::move(b);
    } else {
        expr.desugarExpr = std::move(ce);
    }
    AddCurFile(*expr.desugarExpr, expr.curFile);
    expr.SetTy(expr.desugarExpr->GetTy());
}

/**
 * Option Box happens before type check finished with no errors.
 * All nodes and sema types should be valid.
 */
void AutoBoxing::AddOptionBox(Package& pkg)
{
    std::function<VisitAction(Ptr<Node>)> preVisit = [this](Ptr<Node> node) -> VisitAction {
        // VarDecl also includes ThisParam, FuncParam and macro parameters.
        if (Is<VarDecl>(node)) {
            return AddOptionBoxHandleVarDecl(*StaticCast<VarDecl>(node));
        }
        switch (node->astKind) {
            case ASTKind::ASSIGN_EXPR: return AddOptionBoxHandleAssignExpr(*StaticCast<AssignExpr>(node));
            case ASTKind::CALL_EXPR: return AddOptionBoxHandleCallExpr(*StaticCast<CallExpr>(node));
            case ASTKind::IF_EXPR: return AddOptionBoxHandleIfExpr(*StaticCast<IfExpr>(node));
            case ASTKind::TRY_EXPR: return AddOptionBoxHandleTryExpr(*StaticCast<TryExpr>(node));
            case ASTKind::RETURN_EXPR: return AddOptionBoxHandleReturnExpr(*StaticCast<ReturnExpr>(node));
            case ASTKind::EXCLAVE_EXPR: {
                auto& ee = *StaticCast<ExclaveExpr>(node);
                AddOptionBoxHandleBlock(*ee.body, ee.body->GetTy());
                return VisitAction::WALK_CHILDREN;
            }
            case ASTKind::ARRAY_LIT: return AddOptionBoxHandleArrayLit(*StaticCast<ArrayLit>(node));
            case ASTKind::MATCH_EXPR: return AddOptionBoxHandleMatchExpr(*StaticCast<MatchExpr>(node));
            case ASTKind::TUPLE_LIT: return AddOptionBoxHandleTupleList(*StaticCast<TupleLit>(node));
            case ASTKind::ARRAY_EXPR: return AddOptionBoxHandleArrayExpr(*StaticCast<ArrayExpr>(node));
            default: return VisitAction::WALK_CHILDREN;
        }
    };
    Walker walker(&pkg, preVisit);
    walker.Walk();
}

VisitAction AutoBoxing::AddOptionBoxHandleTupleList(const TupleLit& tl)
{ // Tuple literal allows element been boxed.
    if (!tl.GetTy() || !tl.GetTy()->IsTuple()) {
        return VisitAction::WALK_CHILDREN;
    }
    auto& typeArgs = tl.GetTy()->typeArgs;
    for (size_t i = 0; i < typeArgs.size(); ++i) {
        if (tl.children[i]->GetTy() && typeArgs[i] && NeedBoxOption(tl.children[i]->GetTy(), typeArgs[i])) {
            TryOptionBox(typeArgs[i], *tl.children[i]);
        }
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleMatchExpr(MatchExpr& me)
{
    for (auto& single : me.matchCases) {
        CJC_ASSERT(me.GetTy() && single->exprOrDecls);
        AddOptionBoxHandleBlock(*single->exprOrDecls, me.GetTy());
    }
    for (auto& caseOther : me.matchCaseOthers) {
        CJC_ASSERT(me.GetTy() && caseOther->exprOrDecls);
        AddOptionBoxHandleBlock(*caseOther->exprOrDecls, me.GetTy());
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleArrayLit(ArrayLit& lit)
{
    if (Ty::IsInitialTy(lit.DataTy()) || !lit.GetTy()->IsStructArray()) {
        return VisitAction::WALK_CHILDREN;
    }

    if (lit.GetTy()->typeArgs.size() == 1) {
        auto targetTy = lit.GetTy()->typeArgs[0];
        CJC_NULLPTR_CHECK(targetTy);
        for (auto& child : lit.children) {
            if (child->GetTy() && NeedBoxOption(child->GetTy(), targetTy)) {
                TryOptionBox(targetTy, *child);
            }
        }
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleIfExpr(const IfExpr& ie)
{
    if (!ie.GetTy().IsCorrect() || ie.GetTy()->IsUnitOrNothing() || !ie.thenBody) {
        return VisitAction::WALK_CHILDREN;
    }
    AddOptionBoxHandleBlock(*ie.thenBody, ie.GetTy());
    if (ie.hasElse && ie.elseBody) {
        if (auto block = DynamicCast<Block*>(ie.elseBody.get()); block) {
            AddOptionBoxHandleBlock(*block, ie.GetTy());
        } else if (auto elseIfExpr = DynamicCast<IfExpr*>(ie.elseBody.get());
            elseIfExpr && elseIfExpr->GetTy().IsCorrect() && NeedBoxOption(elseIfExpr->GetTy(), ie.GetTy())) {
            TryOptionBox(ie.GetTy(), *elseIfExpr);
            elseIfExpr->SetTy(ie.GetTy());
        }
    }
    return VisitAction::WALK_CHILDREN;
}

void AutoBoxing::AddOptionBoxHandleBlock(Block& block, ModalTy ty)
{
    // If the block is empty or end with declaration, the last type is 'Unit',
    // otherwise the last type is the type of last expression.
    auto lastExprOrDecl = block.GetLastExprOrDecl();
    ModalTy lastTy = {TypeManager::GetPrimitiveTy(TypeKind::TYPE_UNIT)};
    if (auto expr = DynamicCast<Expr*>(lastExprOrDecl)) {
        lastTy = expr->GetTy();
    }
    if (!lastTy || !NeedBoxOption(lastTy, ty)) {
        return;
    }
    // If the block is empty or end with declaration, we need to insert a unitExpr for box.
    if (Is<Decl>(lastExprOrDecl) || block.body.empty()) {
        auto unitExpr = CreateUnitExpr({TypeManager::GetPrimitiveTy(TypeKind::TYPE_UNIT)});
        unitExpr->curFile = block.curFile;
        lastExprOrDecl = unitExpr.get();
        block.body.emplace_back(std::move(unitExpr));
    }

    if (auto lastExpr = DynamicCast<Expr*>(lastExprOrDecl)) {
        TryOptionBox(ty, *lastExpr);
        block.SetTy(lastExpr->GetTy());
    }
}

VisitAction AutoBoxing::AddOptionBoxHandleTryExpr(TryExpr& te)
{
    if (!te.GetTy().IsCorrect()) {
        return VisitAction::WALK_CHILDREN;
    }
    if (te.tryBlock) {
        AddOptionBoxHandleBlock(*te.tryBlock, te.GetTy());
    }
    for (auto& ce : te.catchBlocks) {
        AddOptionBoxHandleBlock(*ce, te.GetTy());
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleArrayExpr(ArrayExpr& ae)
{
    bool ignore = !ae.GetTy().IsCorrect() || ae.initFunc || ae.args.size() < 1;
    if (ignore) {
        return VisitAction::WALK_CHILDREN;
    }
    CJC_ASSERT(!ae.GetTy()->typeArgs.empty());
    auto targetTy = ae.GetTy()->typeArgs[0];

    Ptr<FuncArg> arg = nullptr;
    if (ae.isValueArray) {
        // For VArray only one argument, and it need option box.
        arg = ae.args[0].get();
    } else if (ae.args.size() > 1) {
        // For RawArray(size, item:T) boxing argIndex is 1, only this case may need option box.
        arg = ae.args[1].get();
    }
    if (arg && arg->expr && arg->expr->GetTy() && targetTy && NeedBoxOption(arg->expr->GetTy(), targetTy)) {
        TryOptionBox(targetTy, *arg->expr);
        arg->SetTy(arg->expr->GetTy());
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleCallExpr(CallExpr& ce)
{
    bool ignored = !ce.baseFunc || !ce.baseFunc->GetTy() || ce.baseFunc->TyKind() != TypeKind::TYPE_FUNC;
    if (ignored) {
        return VisitAction::WALK_CHILDREN;
    }
    auto funcTy = RawStaticCast<FuncTy*>(ce.baseFunc->DataTy());
    unsigned count = 0;
    auto callCheck = [&count, &funcTy, this](auto begin, auto end) {
        for (auto it = begin; it != end; ++it) {
            if (count >= funcTy->paramTys.size()) {
                break;
            }
            auto paramTy = funcTy->paramTys[count];
            // It's possible that childs have different box type, so does not break after match.
            if ((*it)->expr && (*it)->expr->GetTy() && paramTy && NeedBoxOption((*it)->expr->GetTy(), paramTy)) {
                TryOptionBox(paramTy, *(*it)->expr);
                (*it)->SetTy((*it)->expr->GetTy());
            }
            ++count;
        }
    };
    if (ce.desugarArgs.has_value()) {
        callCheck(ce.desugarArgs->begin(), ce.desugarArgs->end());
    } else {
        callCheck(ce.args.begin(), ce.args.end());
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleAssignExpr(const AssignExpr& ae)
{
    if (ae.desugarExpr) {
        return VisitAction::WALK_CHILDREN;
    }
    if (ae.rightExpr->GetTy() && ae.leftValue->GetTy() && NeedBoxOption(ae.rightExpr->GetTy(), ae.leftValue->GetTy())) {
        TryOptionBox(ae.leftValue->GetTy(), *ae.rightExpr);
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleVarDecl(const VarDecl& vd)
{
    if (vd.initializer && vd.initializer->GetTy() && vd.GetTy() && NeedBoxOption(vd.initializer->GetTy(), vd.GetTy())) {
        TryOptionBox(vd.GetTy(), *vd.initializer);
    }
    return VisitAction::WALK_CHILDREN;
}

VisitAction AutoBoxing::AddOptionBoxHandleReturnExpr(const ReturnExpr& re)
{
    if (re.expr && re.refFuncBody && re.refFuncBody->GetTy() && re.refFuncBody->TyKind() == TypeKind::TYPE_FUNC) {
        auto funcTy = RawStaticCast<FuncTy*>(re.refFuncBody->DataTy());
        auto expr = re.desugarExpr ? re.desugarExpr.get() : re.expr.get();
        if (expr->GetTy() && funcTy->retTy && NeedBoxOption(expr->GetTy(), funcTy->retTy)) {
            TryOptionBox(funcTy->retTy, *expr);
        }
    }
    return VisitAction::WALK_CHILDREN;
}
