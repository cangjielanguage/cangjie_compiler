// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements access control check apis.
 */

#include "TypeCheckerImpl.h"

#include <queue>

#include "Diags.h"

#include "cangjie/AST/ASTContext.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/Node.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Modules/ModulesUtils.h"
#include "cangjie/Sema/TypeManager.h"
#include "cangjie/Utils/CheckUtils.h"

using namespace Cangjie;
using namespace AST;
using namespace Sema;

namespace {
bool MaybeStruct(const Ty& ty)
{
    if (!Ty::IsTyCorrect(&ty)) {
        return false;
    } else if (ty.IsStruct()) {
        return true;
    } else if (!ty.IsGeneric()) {
        return false;
    }
    const GenericsTy& gty = static_cast<const GenericsTy&>(ty);
    for (ModalTy upperBound : gty.upperBounds) {
        if (upperBound && MaybeStruct(*upperBound)) {
            return true;
        }
    }
    // It there are non-interface types (e.g., classes) in the upper bounds, `ty` cannot be struct.
    return !Utils::In(gty.upperBounds, [](Ptr<const Ty> ty) {
        CJC_NULLPTR_CHECK(ty);
        return !ty->IsInterface();
    });
};

// An interface bound alone does not rule out a struct receiver.
bool IsReferenceReceiver(const Ty& ty)
{
    return ty.IsClassLike() || (ty.IsGeneric() && TypeCheckUtil::MaybeClassLike(ty) && !MaybeStruct(ty));
}

// Strip parentheses and VArray subscripts to find the expression whose value is being modified.
const Expr& GetMutationBase(const Expr& expr)
{
    auto base = &TypeCheckUtil::UnwrapParenExpr(expr);
    while (auto sub = DynamicCast<SubscriptExpr>(base)) {
        if (!sub->IsVArrayAccess()) {
            break;
        }
        base = &TypeCheckUtil::UnwrapParenExpr(*sub->baseExpr);
    }
    return *base;
}

void CheckMutationInStructNonMut(DiagnosticEngine& diag, const StructDecl& sd, const Expr& expr)
{
    CJC_NULLPTR_CHECK(sd.body);
    // Collect the value type instance members of the `struct`,
    // these `varDecls` are not allowed to be assigned in non-mut function.
    std::unordered_set<Ptr<Decl>> varDecls;
    for (auto& decl : sd.body->decls) {
        if (auto vd = DynamicCast<VarDecl*>(decl.get());
            vd && !vd->TestAttr(Attribute::STATIC) && vd->GetTy().IsCorrect() && !vd->GetTy()->IsArray()) {
            varDecls.emplace(vd);
        }
    }
    auto unwrapParen = [](Ptr<const Expr> e) {
        while (auto pe = DynamicCast<const ParenExpr*>(e)) {
            if (!pe->expr) {
                break;
            }
            e = pe->expr.get();
        }
        return e;
    };
    // Get the `baseExpr` of the form `x` (`RefExpr`) or `this.x.*` (`MemberAccess`).
    // Then check whether the target of the `x` is in the forbidden `varDecls`.
    Ptr<const Expr> baseExpr = &expr;
    while (baseExpr != nullptr) {
        baseExpr = unwrapParen(baseExpr);
        if (!baseExpr) {
            break;
        }
        auto target = baseExpr->GetTarget();
        if (Is<const RefExpr*>(baseExpr)) {
            if (varDecls.find(target) != varDecls.cend()) {
                diag.Diagnose(expr, DiagKind::sema_cannot_modify_var, target->identifier.Val());
            }
            break;
        } else if (auto ma = DynamicCast<const MemberAccess*>(baseExpr); ma) {
            auto maBaseExpr = unwrapParen(ma->baseExpr.get());
            if (maBaseExpr && maBaseExpr->GetTy() && IsReferenceReceiver(*maBaseExpr->GetTy())) {
                // don't check member access of field of class like type, unless it is a member access of this
                // e.g. let T be a class type with field v
                // this.a = T() // this is a mutation to this
                // this.a.v = T() // this is not a mutation, because a is of class type
                break;
            }
            if (auto re = DynamicCast<const RefExpr*>(maBaseExpr);
                re && re->isThis && varDecls.find(target) != varDecls.cend()) {
                diag.Diagnose(expr, DiagKind::sema_cannot_modify_var, target->identifier.Val());
                break;
            }
            baseExpr = maBaseExpr;
        } else {
            break;
        }
    }
}
} // namespace

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::GetAccessibleDecls(
    const ASTContext& ctx, const Expr& e, const std::vector<Ptr<Decl>>& targets) const
{
    std::vector<Ptr<Decl>> res;
    Symbol* currentStruct = nullptr;
    bool queriedCurrentStruct = false;
    for (auto t : targets) {
        if (t == nullptr) {
            continue;
        }
        if (!t->TestAttr(Attribute::PUBLIC) && !queriedCurrentStruct) {
            currentStruct = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, e.scopeName);
            queriedCurrentStruct = true;
        }
        bool ret = TypeCheckUtil::IsLegalAccess(currentStruct, *t, e, importManager, typeManager);
        if (ret) {
            res.emplace_back(t);
        }
    }
    return res;
}

Ptr<Decl> TypeChecker::TypeCheckerImpl::GetAccessibleDecl(
    const ASTContext& ctx, const Expr& e, const std::vector<Ptr<Decl>>& targets) const
{
    auto res = GetAccessibleDecls(ctx, e, targets);
    return res.empty() ? nullptr : res[0];
}

Ptr<Decl> TypeChecker::TypeCheckerImpl::CheckFuncAccessControl(
    const ASTContext& ctx, const Expr& e, const std::vector<Ptr<Decl>>& targets) const
{
    auto accessibleDecl = GetAccessibleDecl(ctx, e, targets);
    bool invalidFuncAccess =
        accessibleDecl == nullptr && !targets.empty() && targets[0] && targets[0]->astKind == ASTKind::FUNC_DECL;
    if (invalidFuncAccess) {
        diag.Diagnose(e, DiagKind::sema_invalid_access_function, targets[0]->identifier.Val());
    }
    return accessibleDecl;
}

bool TypeChecker::TypeCheckerImpl::CheckNonFuncAccessControl(
    const ASTContext& ctx, const Expr& e, const Decl& target) const
{
    Symbol* sym = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, e.scopeName);
    bool ret = TypeCheckUtil::IsLegalAccess(sym, target, e, importManager, typeManager);
    if (!ret) {
        ctx.diag.Diagnose(e, DiagKind::sema_invalid_access_control, target.identifier.Val());
    }
    return ret;
}

void TypeChecker::TypeCheckerImpl::CheckMemberAccessInCtorParamOrCtorArg(const ASTContext& ctx, const FuncDecl& fd)
{
    if (fd.funcBody == nullptr) {
        return;
    }
    for (auto& paramList : fd.funcBody->paramLists) {
        for (auto& fp : paramList->params) {
            if (fp->assignment) {
                CheckIllegalMemberWalker(ctx, fp->assignment.get(), true, "default parameter value of the constructor");
            }
        }
    }
    if (fd.constructorCall != ConstructorCall::NONE && !fd.funcBody->body->body.empty()) {
        if (auto ce = DynamicCast<CallExpr*>(fd.funcBody->body->body.begin()->get()); ce) {
            auto refExpr = As<ASTKind::REF_EXPR>(ce->baseFunc.get());
            if (!refExpr || (!refExpr->isThis && !refExpr->isSuper)) {
                return;
            }
            for (auto& i : ce->args) {
                CheckIllegalMemberWalker(ctx, i.get(), refExpr->isThis, "arguments of constructor call");
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckIllegalMemberWalker(
    const ASTContext& ctx, Ptr<Node> node, bool reportThis, const std::string& errorStr)
{
    Walker walker(node, [this, &ctx, reportThis, errorStr](Ptr<Node> node) -> VisitAction {
        if (auto re = DynamicCast<RefExpr*>(node); re) {
            if (reportThis && re->isThis && re->isAlone) {
                diag.Diagnose(*re, DiagKind::sema_assignment_of_member_variable_cannot_use_this_or_super,
                    re->ref.identifier.Val(), errorStr);
            }
            CheckIllegalMemberHelper(ctx, reportThis, errorStr, *re);
            return VisitAction::WALK_CHILDREN;
        } else if (auto ma = DynamicCast<MemberAccess*>(node); ma) {
            auto refExpr = GetThisOrSuper(ma->baseExpr.get());
            // call member this.xx/super.xx in struct or class constructor
            if (refExpr && ((refExpr->isThis && reportThis) || refExpr->isSuper)) {
                diag.Diagnose(*ma, DiagKind::sema_assignment_of_member_variable_cannot_use_this_or_super,
                    refExpr->ref.identifier.Val(), errorStr);
                return VisitAction::SKIP_CHILDREN;
            }
            if (refExpr) {
                CheckIllegalMemberHelper(ctx, reportThis, errorStr, *ma);
                return VisitAction::SKIP_CHILDREN;
            }
            // Descend into the receiver chain so nested accesses such as this.a.b are checked as well.
            return VisitAction::WALK_CHILDREN;
        } else {
            return VisitAction::WALK_CHILDREN;
        }
    });
    walker.Walk();
}

void TypeChecker::TypeCheckerImpl::CheckIllegalMemberHelper(
    const ASTContext& ctx, bool reportThis, const std::string& errorStr, const NameReferenceExpr& nre)
{
    auto target = nre.GetTarget();
    bool isMemberDecl = target && Utils::In(target->astKind,
        {ASTKind::VAR_DECL, ASTKind::PROP_DECL, ASTKind::FUNC_DECL});
    bool isInstanceMember = isMemberDecl && target->outerDecl && target->outerDecl->IsNominalDecl() &&
        !target->TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::ENUM_CONSTRUCTOR, Attribute::STATIC);
    if (isInstanceMember) {
        Symbol* symOfExprStruct = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, nre.scopeName);
        if (symOfExprStruct == nullptr) {
            return; // If the reference is not inside any structure decl, quit now.
        }
        // The target has been checked that is defined inside nominal declaration.
        Symbol* symOfDeclStruct = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, target->scopeName);
        CJC_NULLPTR_CHECK(symOfDeclStruct);
        CJC_NULLPTR_CHECK(symOfDeclStruct->node);
        CJC_NULLPTR_CHECK(symOfExprStruct->node);
        bool inSameDecl = symOfExprStruct == symOfDeclStruct;
        std::string identifier = nre.astKind == ASTKind::REF_EXPR ? StaticCast<RefExpr>(&nre)->ref.identifier.Val()
                                                                  : StaticCast<MemberAccess>(&nre)->field.Val();
        Position pos =
            nre.astKind == ASTKind::REF_EXPR ? nre.GetBegin() : StaticCast<MemberAccess>(&nre)->field.Begin();
        if (inSameDecl && reportThis) {
            // Report error when this reference and declaration are in same decl.
            diag.Diagnose(
                pos, DiagKind::sema_assignment_of_member_variable_cannot_use_this_or_super, identifier, errorStr);
        } else if (!inSameDecl &&
            typeManager.IsSubtype(symOfExprStruct->node->GetTy(), symOfExprStruct->node->GetTy())) {
            // Report error when this reference and declaration are in decls which have inheritance relation.
            diag.Diagnose(
                pos, DiagKind::sema_assignment_of_member_variable_cannot_use_this_or_super, identifier, errorStr);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckMutationInStruct(const ASTContext& ctx, const Expr& expr) const
{
    const auto& realExpr = GetMutationBase(expr);
    auto target = realExpr.GetTarget();
    auto vd = DynamicCast<VarDecl*>(target);
    if (!vd) {
        return;
    }
    // `static` variables are checked by other functions.
    if (vd->TestAttr(Attribute::STATIC)) {
        return;
    }
    // Immutable VArray bindings already have an assignment diagnostic.
    if (&realExpr != &expr && !vd->isVar) {
        return;
    }
    if (vd->astKind == ASTKind::PROP_DECL) {
        // Direct writes to p or this.p are checked as setter calls. For field.p, keep walking
        // the receiver so a write through a stored struct field cannot bypass the mut check.
        auto ma = DynamicCast<const MemberAccess*>(&realExpr);
        if (!ma || GetThisOrSuper(ma->baseExpr.get())) {
            return;
        }
    }
    Symbol* outFunc = ScopeManager::GetOutMostSymbol(ctx, SymbolKind::FUNC_LIKE, realExpr.scopeName);
    if (!outFunc || !outFunc->node || outFunc->node->TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::MUT)) {
        return;
    }
    Ptr<StructDecl> sd = nullptr;
    Symbol* outDecl = ScopeManager::GetCurOuterDeclOfScopeLevelX(ctx, realExpr, 0);
    // The `expr` may be nested in a `struct` or an `extend` of `struct`, and we use `StructTy` to get the `struct`.
    if (outDecl && outDecl->node->GetTy().IsCorrect() && outDecl->node->GetTy()->IsStruct()) {
        sd = RawStaticCast<StructTy*>(outDecl->node->DataTy())->decl;
    }
    if (!sd) {
        return;
    }
    CheckMutationInStructNonMut(diag, *sd, realExpr);
}

namespace {
void CheckInoutReceiver(DiagnosticEngine& diag, const MemberAccess& access)
{
    Ptr<const Expr> base = access.baseExpr.get();
    while (base) {
        base = &TypeCheckUtil::UnwrapParenExpr(*base);
        auto field = DynamicCast<VarDecl*>(base->GetTarget());
        if (field && field->TestAttr(Attribute::STATIC)) {
            return;
        }
        // An unqualified field can have an implicit class receiver.
        bool implicitClass = base->astKind == ASTKind::REF_EXPR && field && field->outerDecl &&
            field->outerDecl->GetTy() && TypeCheckUtil::MaybeClassLike(*field->outerDecl->GetTy());
        if (implicitClass || (base->GetTy() && TypeCheckUtil::MaybeClassLike(*base->GetTy()))) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_inout_modify_heap_variable, *base);
            return;
        }
        auto member = DynamicCast<const MemberAccess*>(base);
        base = member ? member->baseExpr.get() : nullptr;
    }
}

// Only the root identifies the receiver. local.x can name the same field as this.x.
bool IsReceiverStorage(const Expr& expr)
{
    auto base = &TypeCheckUtil::UnwrapParenExpr(expr);
    while (auto ma = DynamicCast<const MemberAccess*>(base)) {
        if (!ma->baseExpr || (ma->GetTarget() && ma->GetTarget()->TestAttr(Attribute::STATIC))) {
            return false;
        }
        base = &TypeCheckUtil::UnwrapParenExpr(*ma->baseExpr);
    }
    auto ref = DynamicCast<const RefExpr*>(base);
    if (!ref || ref->isThis) {
        return ref && ref->isThis;
    }
    auto field = DynamicCast<VarDecl*>(ref->GetTarget());
    if (!field || !field->outerDecl || field->TestAttr(Attribute::STATIC)) {
        return false;
    }
    auto owner = field->outerDecl;
    return owner->astKind == ASTKind::STRUCT_DECL ||
        (owner->astKind == ASTKind::EXTEND_DECL && owner->GetTy().IsCorrect() && owner->GetTy()->IsStruct());
}

Ptr<const FuncDecl> GetReceiverMutation(Node& node)
{
    if (auto call = DynamicCast<CallExpr*>(&node); call && call->baseFunc && call->resolvedFunction &&
        call->resolvedFunction->TestAttr(Attribute::MUT)) {
        auto& callee = TypeCheckUtil::UnwrapParenExpr(*call->baseFunc);
        if (callee.astKind == ASTKind::REF_EXPR) {
            return call->resolvedFunction;
        }
        auto ma = DynamicCast<MemberAccess*>(&callee);
        if (ma && ma->baseExpr && IsReceiverStorage(*ma->baseExpr)) {
            return call->resolvedFunction;
        }
    }
    auto ref = DynamicCast<NameReferenceExpr*>(&node);
    if (ref && ref->TestAttr(Attribute::LEFT_VALUE)) {
        auto prop = DynamicCast<PropDecl*>(ref->GetTarget());
        if (prop && !prop->setters.empty() && IsReceiverStorage(*ref)) {
            return prop->setters.front().get();
        }
    }
    return nullptr;
}
} // namespace

bool TypeChecker::TypeCheckerImpl::CheckIfUseInout(const FuncDecl& decl)
{
    if (auto found = inoutCache.find(&decl); found != inoutCache.end()) {
        return found->second;
    }
    // Follow only calls on this receiver. Delay negative caching until all reachable
    // bodies have been checked, since a recursive call can precede the actual inout.
    std::vector<Ptr<const FuncDecl>> pending{&decl};
    std::unordered_set<Ptr<const FuncDecl>> visited;
    while (!pending.empty()) {
        auto current = pending.back();
        pending.pop_back();
        if (!visited.emplace(current).second) {
            continue;
        }
        auto cached = inoutCache.find(current);
        if (current->TestAttr(Attribute::RECEIVER_INOUT) || (cached != inoutCache.end() && cached->second)) {
            inoutCache.emplace(&decl, true);
            return true;
        }
        if (cached != inoutCache.end() || !current->funcBody || !current->funcBody->body) {
            continue;
        }
        bool found = false;
        Walker(current->funcBody.get(), [&](Ptr<Node> node) {
            auto arg = DynamicCast<FuncArg*>(node);
            if (arg && arg->withInout && arg->expr && IsReceiverStorage(*arg->expr)) {
                found = true;
                return VisitAction::STOP_NOW;
            }
            if (auto method = GetReceiverMutation(*node)) {
                pending.push_back(method);
            }
            return VisitAction::WALK_CHILDREN;
        }).Walk();
        if (found) {
            inoutCache.emplace(&decl, true);
            return true;
        }
    }
    for (auto method : visited) {
        inoutCache.emplace(method, false);
    }
    return false;
}

// let instance of struct cannot access mut function.
void TypeChecker::TypeCheckerImpl::CheckLetInstanceAccessMutableFunc(
    const ASTContext& ctx, const MemberAccess& ma, const Decl& target)
{
    CJC_NULLPTR_CHECK(ma.baseExpr);
    if (!target.TestAttr(Attribute::MUT) || !ma.baseExpr->GetTy() || !MaybeStruct(*ma.baseExpr->GetTy())) {
        return;
    }
    if (auto prop = DynamicCast<const PropDecl*>(&target)) {
        if (ma.TestAttr(Attribute::LEFT_VALUE) && !prop->setters.empty() && CheckIfUseInout(*prop->setters.front())) {
            CheckInoutReceiver(diag, ma);
        }
        return;
    }
    auto method = DynamicCast<const FuncDecl*>(&target);
    if (!method) {
        return;
    }
    if (CheckIfUseInout(*method)) {
        CheckInoutReceiver(diag, ma);
    }
    Ptr<const MemberAccess> tempMa = &ma;
    while (tempMa->baseExpr != nullptr) {
        auto baseExpr = &TypeCheckUtil::UnwrapParenExpr(*tempMa->baseExpr);
        // If the target of the `baseExpr` is a property or a `VarDecl` introduced by `let`, and it is of value type,
        // it cannot access mutable function.
        auto vd = DynamicCast<VarDecl*>(baseExpr->GetTarget());
        bool immutableAccessMutableFunc = vd && (vd->astKind == ASTKind::PROP_DECL || !vd->isVar) &&
            vd->GetTy().IsCorrect() && !vd->GetTy()->IsClassLike();
        if (immutableAccessMutableFunc) {
            DiagImmutableAccessMutableFunc(diag, ma, *tempMa);
            return;
        }
        if (baseExpr->astKind == ASTKind::MEMBER_ACCESS) {
            tempMa = StaticAs<ASTKind::MEMBER_ACCESS>(baseExpr);
        } else if (baseExpr->astKind == ASTKind::REF_EXPR) {
            break;
        } else if (baseExpr->GetTy().IsCorrect() && !IsReferenceReceiver(*baseExpr->GetTy())) {
            DiagImmutableAccessMutableFunc(diag, ma, *tempMa);
            return;
        } else {
            break;
        }
    }
    if (ma.callOrPattern == nullptr) {
        auto range = ma.field.ZeroPos() ? MakeRange(ma.begin, ma.end) : MakeRange(ma.field);
        auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_use_mutable_func_alone, ma, range, ma.field.Val());
        builder.AddNote(
            target, MakeRangeForDeclIdentifier(target), "'" + target.identifier + "' is a mutable funciton");
    } else {
        CheckMutationInStruct(ctx, *ma.baseExpr);
    }
}

// An implicit member reference `a` inside a member function uses the current instance as receiver.
// Like explicit `this.a`, a struct's mut function cannot be used as a function value (only called).
void TypeChecker::TypeCheckerImpl::CheckImplicitRefAccessMutableFunc(
    const ASTContext& ctx, const RefExpr& re, const Decl& target)
{
    if (target.astKind != ASTKind::FUNC_DECL || !target.TestAttr(Attribute::MUT) || re.callOrPattern ||
        target.TestAnyAttr(Attribute::STATIC, Attribute::GLOBAL) || !target.IsMemberDecl()) {
        return;
    }
    auto outerDecl = TypeCheckUtil::GetCurInheritableDecl(ctx, re.scopeName);
    if (!outerDecl) {
        return;
    }
    // In a static context, the non-static member access diagnostic takes precedence over the mut
    // method reference check.
    auto curFuncBody = TypeCheckUtil::GetCurFuncBody(ctx, re.scopeName);
    if (curFuncBody && curFuncBody->TestAttr(Attribute::STATIC)) {
        return;
    }
    // A non-mut instance function already reports that it cannot access a mut function; do not emit
    // a second diagnostic for the same implicit reference there.
    auto funcSrc = ScopeManager::GetOutMostSymbol(ctx, SymbolKind::FUNC, re.scopeName);
    if (funcSrc && Is<FuncDecl>(funcSrc->node)) {
        auto outerFd = RawStaticCast<FuncDecl*>(funcSrc->node);
        if (!outerFd->TestAttr(Attribute::MUT) && !outerFd->TestAttr(Attribute::CONSTRUCTOR) &&
            !outerFd->TestAttr(Attribute::PRIMARY_CONSTRUCTOR) && outerFd->outerDecl &&
            !outerFd->TestAttr(Attribute::STATIC)) {
            return;
        }
    }
    auto receiverTy = GetReceiverTy(ctx, re);
    if (!receiverTy.IsCorrect() || !MaybeStruct(*receiverTy)) {
        return;
    }
    auto range = MakeRange(re.ref.identifier);
    auto builder =
        diag.DiagnoseRefactor(DiagKindRefactor::sema_use_mutable_func_alone, re, range, re.ref.identifier.Val());
    builder.AddNote(target, MakeRangeForDeclIdentifier(target), "'" + target.identifier + "' is a mutable funciton");
}
