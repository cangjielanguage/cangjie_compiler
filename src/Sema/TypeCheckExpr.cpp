// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements typecheck apis for exprs.
 */

#include "TypeCheckerImpl.h"

#include "TypeCheckUtil.h"
#include "cangjie/Frontend/CompilerInstance.h"

using namespace Cangjie;
using namespace AST;
using namespace TypeCheckUtil;

namespace {
bool IsLocalDeclOutOfFuncBody(const Decl& decl, const FuncBody& curFuncBody)
{
    // Return false if the decl is member variable.
    if (decl.outerDecl && decl.outerDecl->IsNominalDecl()) {
        return false;
    }
    // Return true if the decl is not toplevel (which scope level is 0) and not in funcBody.
    return decl.scopeLevel > 0 && decl.scopeLevel < curFuncBody.scopeLevel;
}

/**
 * Whether @p decl is a function or a property the user declared as one.
 *
 * A field of an @ObjCImpl moves to the registry companion and is left standing as a generated property, which
 * is what another package sees of it. That desugaring must not narrow what the language allows, so the rules
 * that tell a property from a field keep seeing the field.
 *
 * A field of an @ObjCMirror is not the same case, even though it too is written as one and desugared into a
 * property: it names an instance variable of the Objective-C object the mirror stands for, and reading it is
 * a call against that object's handle. So actually, it is a member of another object, not declared by the user.
 */
bool IsDeclaredFuncOrProp(const Decl& decl)
{
    return decl.IsFuncOrProp() && !decl.TestAttr(Attribute::OBJ_C_EXPORT_MOVED_MEMBER_PROXY);
}

bool IsInheritedMember(TypeManager& typeManager, Decl& owner, Ptr<Decl> memberOwner)
{
    bool inheritedMember = memberOwner && (memberOwner->astKind == ASTKind::CLASS_DECL ||
        (owner.astKind == ASTKind::STRUCT_DECL && memberOwner->astKind == ASTKind::INTERFACE_DECL));
    if (!inheritedMember || !owner.GetTy().IsCorrect() || !memberOwner->GetTy().IsCorrect()) {
        return false;
    }
    if (typeManager.IsSubtype(owner.GetTy(), memberOwner->GetTy())) {
        return true;
    }
    // A member of a generic declaration can be inherited through a concrete instantiation.
    auto inheritable = DynamicCast<InheritableDecl*>(&owner);
    return inheritable && Utils::In(inheritable->GetAllSuperDecls(), [memberOwner](auto super) {
        return super == memberOwner;
    });
}
} // namespace

void TypeChecker::TypeCheckerImpl::UpdateAnyTy()
{
    auto anyDecl = importManager.GetCoreDecl<InterfaceDecl>("Any");
    if (anyDecl && anyDecl->GetTy().IsCorrect()) {
        typeManager.SetSemaAnyTy(anyDecl->DataTy());
    }
}

void TypeChecker::TypeCheckerImpl::UpdateCTypeTy()
{
    if (!ci->invocation.globalOptions.implicitPrelude) {
        return;
    }
    auto ctypeDecl = importManager.GetCoreDecl<InterfaceDecl>(CTYPE_NAME);
    if (ctypeDecl && ctypeDecl->GetTy().IsCorrect()) {
        typeManager.SetSemaCTypeTy(ctypeDecl->DataTy());
    }
}

bool TypeChecker::TypeCheckerImpl::CheckLegalAccessFromStaticFunc(
    const ASTContext& ctx, const RefExpr& re, const Decl& decl)
{
    auto curFuncBody = GetCurFuncBody(ctx, re.scopeName);
    // First make sure we are in a static function, and target is not constructor function.
    if (!curFuncBody || !curFuncBody->TestAttr(AST::Attribute::STATIC) || decl.TestAttr(AST::Attribute::STATIC) ||
        IsClassOrEnumConstructor(decl)) {
        return true;
    }
    // Check if the reference is a non-static member of current structure declaration.
    Symbol* symOfCurStruct = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, re.scopeName);
    CJC_NULLPTR_CHECK(symOfCurStruct);
    CJC_NULLPTR_CHECK(re.curFile);
    std::vector<Ptr<Decl>> decls;
    if (auto typeDecl = Ty::GetDeclPtrOfTy(symOfCurStruct->node->GetTy())) {
        decls = FieldLookup(ctx, typeDecl, decl.identifier, {.baseTy = typeDecl->GetTy(), .file = re.curFile});
    } else {
        decls = ExtendFieldLookup(ctx, *re.curFile, symOfCurStruct->node->DataTy(), decl.identifier);
    }
    auto diagForInvalidAccess = [this](const RefExpr& re, const Decl& decl, const FuncBody& curFuncBody) {
        if (curFuncBody.funcDecl) {
            std::string identifier =
                curFuncBody.funcDecl->TestAttr(AST::Attribute::COMPILER_ADD) && curFuncBody.funcDecl->ownerFunc
                ? curFuncBody.funcDecl->ownerFunc->identifier
                : curFuncBody.funcDecl->identifier;
            if (curFuncBody.funcDecl->propDecl) {
                // set or get in property
                std::string propDeclName = "*et";
                identifier = curFuncBody.funcDecl->identifier.Val().substr(identifier.size() - propDeclName.size());
            }
            diag.Diagnose(
                re, DiagKind::sema_static_function_cannot_access_non_static_member, decl.identifier.Val(), identifier);
        } else {
            diag.Diagnose(re, DiagKind::sema_static_lambdaExpr_cannot_access_non_static, decl.identifier.Val());
        }
    };
    for (auto it : decls) {
        if (it == &decl) {
            // This function guarantees the curFuncBody is not nullptr.
            diagForInvalidAccess(re, decl, *curFuncBody);
            return false;
        }
    }
    return true;
}

void TypeChecker::TypeCheckerImpl::SetCaptureKind(
    const ASTContext& ctx, const NameReferenceExpr& nre, FuncBody& curFuncBody) const
{
    auto decl = nre.GetTarget();
    CJC_NULLPTR_CHECK(decl);
    auto targetFB = GetCurFuncBody(ctx, decl->scopeName);
    bool isLocal = !decl->TestAttr(Attribute::GLOBAL) && !decl->outerDecl; // Not global and not member variable.
    if (targetFB != nullptr || isLocal) { // Capture a decl in funcBody.
        if (targetFB == &curFuncBody) {
            return;
        }
        if (auto varDecl = DynamicCast<VarDecl*>(decl); varDecl) {
            varDecl->EnableAttr(AST::Attribute::IS_CAPTURE);
            if (varDecl->isVar) {
                curFuncBody.capturedVars.emplace(&nre);
                curFuncBody.captureKind = CaptureKind::CAPTURE_VAR;
            }
        } else if (Is<FuncDecl>(decl)) {
            decl->EnableAttr(AST::Attribute::IS_CAPTURE);
        }
        return;
    }
    // Capture a decl in toplevel block.
    if (IsLocalDeclOutOfFuncBody(*decl, curFuncBody)) {
        if (auto varDecl = DynamicCast<VarDecl*>(decl); varDecl) {
            if (varDecl->isVar) {
                curFuncBody.captureKind = CaptureKind::CAPTURE_VAR;
            }
            if (!varDecl->TestAttr(AST::Attribute::GLOBAL) && !varDecl->TestAttr(AST::Attribute::IS_CAPTURE) &&
                varDecl->outerDecl == nullptr) {
                varDecl->EnableAttr(AST::Attribute::IS_CAPTURE);
            }
        } else if (Is<FuncDecl>(decl) && !decl->TestAttr(AST::Attribute::GLOBAL) && decl->outerDecl == nullptr) {
            decl->EnableAttr(AST::Attribute::IS_CAPTURE);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CanTargetOfRefBeCaptured(
    const ASTContext& ctx, const NameReferenceExpr& nre, const Decl& decl, const FuncBody& curFuncBody) const
{
    CanTargetOfRefBeCapturedCaseNominalDecl(ctx, nre, decl, curFuncBody);
    CanTargetOfRefBeCapturedCaseMutFunc(ctx, nre, decl, curFuncBody);
}

void TypeChecker::TypeCheckerImpl::CanTargetOfRefBeCapturedCaseNominalDecl(
    const ASTContext& ctx, const NameReferenceExpr& nre, const Decl& decl, const FuncBody& curFuncBody) const
{
    auto funcSrc = ScopeManager::GetOutMostSymbol(ctx, SymbolKind::FUNC, nre.scopeName);
    if (!funcSrc) {
        return;
    }
    CJC_NULLPTR_CHECK(funcSrc->node);
    auto fd = StaticCast<FuncDecl*>(funcSrc->node);
    if (GetCurFuncBody(ctx, decl.scopeName)) {
        return;
    }
    // Only nested functions and lambdas can capture the constructor's receiver.
    if ((curFuncBody.funcDecl && curFuncBody.funcDecl->TestAttr(Attribute::CONSTRUCTOR)) ||
        decl.TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::STATIC) || !fd->TestAttr(Attribute::CONSTRUCTOR)) {
        return;
    }
    CJC_NULLPTR_CHECK(fd->outerDecl);
    bool inStruct = fd->outerDecl->astKind == ASTKind::STRUCT_DECL;
    bool inInheritableClass = fd->outerDecl->astKind == ASTKind::CLASS_DECL &&
        fd->outerDecl->TestAnyAttr(Attribute::ABSTRACT, Attribute::OPEN);
    bool needCheck = inStruct || decl.TestAttr(Attribute::IN_STRUCT) || inInheritableClass;
    if (!needCheck) {
        return;
    }
    if (fd->outerDecl == decl.outerDecl || IsInheritedMember(typeManager, *fd->outerDecl, decl.outerDecl)) {
        diag.Diagnose(nre, DiagKind::sema_illegal_capture_this,
            decl.TestAttr(Attribute::IN_STRUCT) || inStruct ? "struct" : "inheritable class");
    }
}

void TypeChecker::TypeCheckerImpl::CanTargetOfRefBeCapturedCaseMutFunc(
    const ASTContext& ctx, const NameReferenceExpr& nre, const Decl& decl, const FuncBody& curFuncBody) const
{
    auto funcSrc = ScopeManager::GetOutMostSymbol(ctx, SymbolKind::FUNC, nre.scopeName);
    if (funcSrc && Is<FuncDecl>(funcSrc->node)) {
        auto fd = RawStaticCast<FuncDecl*>(funcSrc->node);
        // An unqualified instance member uses this even when its implementation comes from an interface.
        bool implicitReceiver = nre.astKind == ASTKind::REF_EXPR && decl.IsFuncOrProp() &&
            IsInstanceMember(decl) && !IsClassOrEnumConstructor(decl);
        bool structField = decl.astKind == ASTKind::VAR_DECL && decl.TestAttr(Attribute::IN_STRUCT);
        if (IsNestedInMutFunc(curFuncBody, *fd) && (structField || implicitReceiver)) {
            diag.Diagnose(nre, DiagKind::sema_capture_this_or_instance_field_in_func, decl.identifier.Val(),
                "mutable function '" + fd->identifier + "'");
        }
        // Fields may be accessed directly in the finalizer body, but cannot be captured by a nested
        // function or lambda, which would extend their lifetime past the finalizer.
        bool isCapturedField =
            curFuncBody.funcDecl != fd && decl.astKind == ASTKind::VAR_DECL;
        bool isInstanceMember = IsDeclaredFuncOrProp(decl) || isCapturedField;
        if (fd->IsFinalizer() && decl.TestAnyAttr(AST::Attribute::IN_CLASSLIKE, AST::Attribute::IN_EXTEND) &&
            !decl.TestAttr(AST::Attribute::CONSTRUCTOR) && isInstanceMember &&
            !decl.TestAttr(AST::Attribute::STATIC)) {
            diag.Diagnose(
                nre, DiagKind::sema_capture_this_or_instance_field_in_func, decl.identifier.Val(), "finalizer");
        }
    }
}

// Immutable function cannot access mutable function.
void TypeChecker::TypeCheckerImpl::CheckImmutableFuncAccessMutableFunc(
    const Position& pos, const Node& srcNode, const Decl& destNode, bool isLeftStructValue) const
{
    // Only need to check mutable accessing for struct 's var property.
    bool accessMutableTarget = (destNode.astKind == ASTKind::FUNC_DECL && destNode.TestAttr(AST::Attribute::MUT)) ||
        (destNode.astKind == ASTKind::PROP_DECL && isLeftStructValue && static_cast<const PropDecl&>(destNode).isVar);
    bool bothInstance = !srcNode.TestAttr(AST::Attribute::STATIC) && !destNode.TestAttr(AST::Attribute::STATIC);
    if (auto fdSrc = DynamicCast<const FuncDecl*>(&srcNode); fdSrc && !fdSrc->TestAttr(AST::Attribute::MUT) &&
        fdSrc->outerDecl != nullptr && bothInstance && !fdSrc->TestAttr(AST::Attribute::CONSTRUCTOR) &&
        !fdSrc->TestAttr(AST::Attribute::PRIMARY_CONSTRUCTOR) && accessMutableTarget) {
        std::string srcName = fdSrc->isGetter ? "get" : fdSrc->identifier.Val();
        std::string dstName = destNode.astKind == ASTKind::PROP_DECL ? "set" : destNode.identifier.Val();
        diag.Diagnose(srcNode, pos, DiagKind::sema_immutable_function_cannot_access_mutable_function, srcName, dstName);
    }
}

void TypeChecker::TypeCheckerImpl::CheckForbiddenFuncReferenceAccess(
    const Position& pos, const FuncDecl& fd, const Decl& decl) const
{
    if (!fd.outerDecl || !decl.outerDecl || !IsDeclaredFuncOrProp(decl) ||
        decl.TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::STATIC)) {
        return; // Only check for instance function and property, except constructor and static member.
    }
    // Calling any member function or property in constructor of an inheritable class is forbidden.
    auto inOpenClassCtor = fd.outerDecl->astKind == ASTKind::CLASS_DECL && fd.TestAttr(AST::Attribute::CONSTRUCTOR) &&
        fd.outerDecl->TestAnyAttr(AST::Attribute::OPEN, AST::Attribute::ABSTRACT);
    bool useMemberInCtor = inOpenClassCtor && decl.TestAnyAttr(AST::Attribute::IN_CLASSLIKE, AST::Attribute::IN_EXTEND);
    if (useMemberInCtor) {
        diag.Diagnose(fd, pos, DiagKind::sema_illegal_member_used_in_open_constructor, DeclKindToString(decl),
            decl.identifier.Val(), fd.outerDecl->identifier.Val());
    }
    // Finalizer is only allowed in class.
    // spec rule: this.xx, super.xx or current member (function or property) is forbidden in class finalizer.
    if (fd.IsFinalizer() && typeManager.IsSubtype(fd.outerDecl->GetTy(), decl.outerDecl->GetTy())) {
        // A mirror's field reads as a field but is state of the Objective-C object behind the mirror, so
        // naming what it really is beats reporting the property it was desugared into.
        std::string type = decl.TestAttr(Attribute::OBJ_C_FOREIGN, Attribute::DESUGARED_FOREIGN_FIELD)
            ? "field of an Objective-C mirror"
            : (decl.astKind == ASTKind::PROP_DECL ? "property" : "function");
        diag.DiagnoseRefactor(DiagKindRefactor::sema_instance_func_cannot_be_used_in_finalizer, pos, type);
    }
}

void TypeChecker::TypeCheckerImpl::MarkAndCheckRefExprVarCaptureStatus(
    const ASTContext& ctx, const NameReferenceExpr& nre) const
{
    auto target = nre.GetTarget();
    if (!target || target->IsTypeDecl()) {
        return;
    }
    auto curFuncBody = GetCurFuncBody(ctx, nre.scopeName);
    if (!curFuncBody) {
        return;
    }
    // Global or static variable decl is not treated as capture.
    bool canBeCaptured = !target->TestAnyAttr(Attribute::STATIC, Attribute::GLOBAL);
    if (canBeCaptured) {
        CanTargetOfRefBeCaptured(ctx, nre, *target, *curFuncBody);
        SetCaptureKind(ctx, nre, *curFuncBody);
    }
    if (nre.astKind == ASTKind::REF_EXPR) {
        CheckWarningOfCaptureVariable(ctx, StaticCast<const RefExpr&>(nre));
    }
}

Ptr<Decl> TypeChecker::TypeCheckerImpl::GetRealTarget(Ptr<Expr> const node, Ptr<Decl> const target)
{
    std::vector<Ptr<Decl>> targets = {target};
    HandleAlias(node, targets);
    return targets[0];
}

void TypeChecker::TypeCheckerImpl::SubstituteTypeForTypeAliasTypeMapping(
    const TypeAliasDecl& tad, const std::vector<AST::DataTy>& typeArgs, TypeSubst& typeMapping) const
{
    if (!tad.generic || tad.generic->typeParameters.size() != typeArgs.size()) {
        return;
    }
    auto argsNum = tad.generic->typeParameters.size();
    // First, create a mapping from type alias parameters to provided type arguments
    TypeSubst aliasParamMapping;
    for (size_t i = 0; i < argsNum; ++i) {
        if (tad.generic->typeParameters[i]->GetTy().IsCorrect() && Ty::IsTyCorrect(typeArgs[i])) {
            if (auto declGenParam = DynamicCast<TyVar>(tad.generic->typeParameters[i]->DataTy())) {
                aliasParamMapping[declGenParam] = typeArgs[i];
            }
        }
    }
    // Then, substitute type alias parameters by the generated type mapping.
    for (auto& it : typeMapping) {
        it.second = typeManager.SubstituteTypeAliasInTy({it.second}, true, aliasParamMapping).Ty();
    }
}

/**
 * Typealias's may be used recursively, so generate a typeMapping from used typealias decl to inner most typealias.
 *   type A<T0> = T0*T0
 *   type A1<T1> = A<T1>
 * Generate T0->T1.
 *   type B<T> = A<Rune>
 *   type C = B<Int64>
 * Generate T0->Rune for B and C.
 */
TypeSubst TypeChecker::TypeCheckerImpl::GenerateTypeMappingForTypeAliasDecl(const TypeAliasDecl& tad) const
{
    std::unordered_set<Ptr<const TypeAliasDecl>> visited;
    return GenerateTypeMappingForTypeAliasDeclVisit(tad, visited);
}

TypeSubst TypeChecker::TypeCheckerImpl::GenerateTypeMappingForTypeAliasDeclVisit(
    const TypeAliasDecl& tad, std::unordered_set<Ptr<const TypeAliasDecl>>& visited) const
{
    TypeSubst typeMapping;
    if (!tad.type) {
        return typeMapping;
    }
    if (visited.count(&tad) > 0) {
        return typeMapping;
    } else {
        visited.emplace(&tad);
    }
    const auto& body = UnwrapParenType(*tad.type);
    auto target = body.GetTarget();
    if (!target || !tad.type->GetTy().IsCorrect()) {
        return typeMapping;
    }
    if (target->astKind != ASTKind::TYPE_ALIAS_DECL) {
        // For target which is not typealias decl, generate typeMapping from used genericTy to itself.
        if (body.GetTy()->IsFunc()) {
            return typeMapping;
        }
        // Include parameters nested in arguments such as Box<Array<X>> before substituting the next alias.
        for (auto ty : body.GetTy()->GetGenericTyArgs()) {
            typeMapping[StaticCast<GenericsTy*>(ty.Ty())] = ty.Ty();
        }
        return typeMapping;
    }

    auto targetTad = RawStaticCast<TypeAliasDecl*>(target);
    typeMapping = GenerateTypeMappingForTypeAliasDeclVisit(*targetTad, visited);
    // Get used typeArguments of current typealias decl.
    // eg. have 'type A1<T> = Type<Rune, T>' & 'type B1<X> = A1<X>'
    //     current tad is B1, target is A1. We need to collect X here.
    //  or have 'type A2<T, K> = Type<Rune, T>' & 'type B2<X> = A2<Int64, X>'
    //     current tad is B2, target is A1. We need to collect 'Int64 & X' here.
    std::vector<AST::DataTy> typeArgs;
    for (auto& it : body.GetTypeArgs()) {
        typeArgs.push_back(it->DataTy());
    }
    SubstituteTypeForTypeAliasTypeMapping(*targetTad, typeArgs, typeMapping);
    return typeMapping;
}

static void MarkOmittedAliasArguments(TypeManager& manager, NameReferenceExpr& ref)
{
    // Preserve explicitly supplied outer type variables. Only omitted arguments need inference placeholders.
    for (auto& arg : ref.typeArguments) {
        if (arg && arg->GetTy().IsCorrect()) {
            arg->SetTy(manager.SubstituteTypeAliasInTy(arg->GetTy(), true, {}));
        }
    }
}

void TypeChecker::TypeCheckerImpl::HandleAlias(Ptr<Expr> expr, std::vector<Ptr<Decl>>& targets)
{
    for (auto& target : targets) {
        if (!target || target->astKind != ASTKind::TYPE_ALIAS_DECL) {
            continue;
        }
        auto aliasDecl = StaticCast<TypeAliasDecl*>(target);
        if (aliasDecl->type == nullptr) {
            continue;
        }
        auto innerTypeAliasTarget = GetLastTypeAliasTarget(*aliasDecl);
        auto realTarget = UnwrapParenType(*innerTypeAliasTarget->type).GetTarget();
        if (!realTarget) {
            continue;
        }
        if (auto ref = DynamicCast<NameReferenceExpr*>(expr); ref && Is<CallExpr>(ref->callOrPattern) &&
            realTarget->astKind == ASTKind::GENERIC_PARAM_DECL) {
            // Preserve the alias arguments for conversions such as Identity<Int64>(x).
            auto mapping = GenerateTypeMappingForTypeAliasUse(*aliasDecl, *ref);
            auto ty = typeManager.SubstituteTypeAliasInTy(
                typeManager.GetInstantiatedTy(aliasDecl->type->GetTy(), mapping));
            if (ty.IsCorrect() && (ty->IsNumeric() || ty->IsRune())) {
                continue;
            }
        }
        target = realTarget;
        if (auto ref = DynamicCast<NameReferenceExpr*>(expr)) {
            auto wasEmpty = ref->typeArguments.empty();
            auto typeMapping = GenerateTypeMappingForTypeAliasUse(*aliasDecl, *ref);
            SubstituteTypeArguments(*innerTypeAliasTarget, ref->typeArguments, typeMapping);
            if (wasEmpty && aliasDecl->generic && !typeMapping.empty()) {
                MarkOmittedAliasArguments(typeManager, *ref);
            }
            // Try to insert new typeArguments to ref's instTys.
            UpdateInstTysWithTypeArgs(*ref);
            if (wasEmpty && !ref->typeArguments.empty()) {
                ref->compilerAddedTyArgs = true;
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckWarningOfCaptureVariable(const ASTContext& ctx, const RefExpr& re) const
{
    auto target = re.GetTarget();
    if (!Is<VarDecl>(target) || Is<FuncParam>(target)) {
        return;
    }
    auto funcSym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, re.scopeName);
    while (target != nullptr && funcSym != nullptr && funcSym->scopeLevel > target->scopeLevel) {
        auto funcScope = funcSym->scopeName.substr(0, funcSym->scopeName.find('_'));
        // If has another a same name decl in inter scope, should report a warning.
        auto decls = ctx.GetDeclsByName({target->identifier, funcScope});
        for (auto decl : decls) {
            if (!Is<VarDecl>(decl) || decl->identifier != target->identifier) {
                continue;
            }
            diag.Diagnose(
                re, DiagKind::sema_capture_has_shadow_variable, target->identifier.Val(), target->begin, decl->begin);
            return;
        }
        funcSym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, funcSym->scopeName);
    }
}

bool TypeChecker::TypeCheckerImpl::CheckOptionBox(ModalTy target, ModalTy ty)
{
    if (typeManager.IsSubtype(ty, target)) {
        return true;
    }
    if (!Ty::IsTyCorrect(target) || !target->IsCoreOptionType()) {
        return false;
    }
    if (typeManager.IsTyEqual(ty, target)) {
        return true;
    }
    ModalTy curTarget = target;
    while (Ty::IsTyCorrect(curTarget) && curTarget->IsCoreOptionType()) {
        CJC_ASSERT(curTarget->typeArgs.size() == 1);
        curTarget = curTarget->typeArgs[0];
        if (typeManager.IsTyEqual(ty, curTarget)) {
            return true;
        }
    }
    return false;
}
