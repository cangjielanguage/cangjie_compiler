// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements CFFI typecheck apis.
 */

#include "TypeCheckerImpl.h"

#include "NativeFFI/ArkTS/ArkTSInterop.h"
#include "TypeCheckUtil.h"

#include "cangjie/AST/Utils.h"

using namespace Cangjie;
using namespace Cangjie::AST;
using namespace TypeCheckUtil;

namespace {
void CheckAnnoC(const Decl& decl, const Annotation& anno, DiagnosticEngine& diag)
{
    if (!anno.args.empty()) {
        diag.Diagnose(*anno.args[0], DiagKind::sema_annotation_error_arg_num, "@C", "no");
    }
    auto generic = decl.GetGeneric();
    if (decl.astKind == ASTKind::FUNC_DECL && generic) {
        diag.Diagnose(*generic, generic->leftAnglePos, DiagKind::sema_cffi_cannot_have_type_param,
            std::string{CFUNC_NAME});
    }
    if (Utils::NotIn(decl.astKind, {ASTKind::FUNC_DECL, ASTKind::STRUCT_DECL})) {
        diag.Diagnose(anno, DiagKind::sema_illegal_use_of_annotation, DeclKindToString(decl), "@C");
    } else if (decl.outerDecl != nullptr || decl.scopeLevel > 0) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_illegal_scope_use_of_annotation, anno, "@C");
    }
}

void CheckAnnoCallingConv(Decl& decl, const Annotation& anno, DiagnosticEngine& diag)
{
    if (decl.outerDecl != nullptr || decl.scopeLevel > 0) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_illegal_scope_use_of_annotation, anno, "@CallingConv");
        return;
    }
    if (decl.astKind != ASTKind::FUNC_DECL || (!IsExternalForeign(decl) && !decl.TestAttr(Attribute::C))) {
        // Will be replaced with anno->identifier.
        diag.DiagnoseRefactor(DiagKindRefactor::sema_only_cfunc_can_use_annotation, anno, "@CallingConv");
        return;
    }
    if (anno.args.size() != 1) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_annotation_error_arg_num, anno, "@CallingConv", "one");
        return;
    }
    if (auto refExpr = DynamicCast<RefExpr*>(anno.args.front()->expr.get()); refExpr) {
        std::unordered_map<std::string, Attribute> callingConvMap = {
            {"CDECL", Attribute::C},
        };
        if (callingConvMap.find(refExpr->ref.identifier) == callingConvMap.end()) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_annotation_calling_conv_not_support, anno, refExpr->ref.identifier.Val());
            return;
        }
        decl.EnableAttr(callingConvMap[refExpr->ref.identifier]);
    } else {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_annotation_invalid_args_type, anno, "@CallingConv");
    }
}

void CheckAnnoFastNative(const Decl& decl, const Annotation& anno, DiagnosticEngine& diag)
{
    if (!anno.args.empty()) {
        diag.Diagnose(*anno.args[0], DiagKind::sema_annotation_error_arg_num, "@FastNative", "no");
    }
    if (decl.astKind != ASTKind::FUNC_DECL || !IsExternalForeign(decl)) {
        // Will be merged with sema_illegal_scope_use_of_annotation.
        std::string prefix = decl.astKind == ASTKind::FUNC_DECL ? "non-foreign " : "";
        diag.Diagnose(anno, DiagKind::sema_illegal_use_of_annotation, prefix + DeclKindToString(decl), "@FastNative");
        return;
    }
    if (decl.outerDecl != nullptr || decl.scopeLevel > 0) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_illegal_scope_use_of_annotation, anno, "@FastNative");
    }
}

void CheckAnnoFrozen(const Decl& decl, const Annotation& anno, DiagnosticEngine& diag)
{
    if (!anno.args.empty()) {
        diag.Diagnose(*anno.args[0], DiagKind::sema_annotation_error_arg_num, "@Frozen", "no");
    }
    if (decl.astKind != ASTKind::FUNC_DECL && decl.astKind != ASTKind::PROP_DECL) {
        // Will be merged with sema_illegal_scope_use_of_annotation.
        diag.Diagnose(anno, DiagKind::sema_illegal_use_of_annotation, DeclKindToString(decl), "@Frozen");
        return;
    }
    if (decl.outerDecl != nullptr && decl.outerDecl->astKind == ASTKind::FUNC_DECL) {
        diag.Diagnose(anno, DiagKind::sema_illegal_use_of_annotation, "local function", "@Frozen");
    }
}

using AnnoCheckMap = std::unordered_map<AnnotationKind, std::function<void(Decl&, Annotation&, DiagnosticEngine&)>>;

AnnoCheckMap& GetAnnoCheckMap()
{
    static AnnoCheckMap annoCheckMap = {
        {AnnotationKind::C, CheckAnnoC},
        {AnnotationKind::CALLING_CONV, CheckAnnoCallingConv},
        {AnnotationKind::FASTNATIVE, CheckAnnoFastNative},
        {AnnotationKind::FROZEN, CheckAnnoFrozen},
        {AnnotationKind::ARKTS_RAW_VALUE, Native::FFI::ArkTS::CheckAnnoRawValue},
    };
    return annoCheckMap;
}

bool IsZeroSizedTy(DataTy ty)
{
    std::unordered_set<DataTy> traversesCache;
    std::function<bool(DataTy ty)> isZeroSizedTy = [&isZeroSizedTy, &traversesCache](DataTy ty) {
        if (ty->IsUnitOrNothing()) {
            return true;
        }
        if (!ty->IsStruct()) {
            return false;
        }
        if (traversesCache.find(ty) != traversesCache.end()) {
            return false;
        }
        traversesCache.insert(ty);
        auto decl = Ty::GetDeclPtrOfTy(ty);
        CJC_ASSERT(decl != nullptr && decl->astKind == ASTKind::STRUCT_DECL);
        auto sd = StaticCast<StructDecl*>(decl);
        auto& body = sd->body;
        for (auto& member : body->decls) {
            CJC_NULLPTR_CHECK(member);
            if (member->astKind != ASTKind::VAR_DECL || member->TestAttr(Attribute::STATIC)) {
                continue;
            }
            CJC_ASSERT(member->GetTy().IsCorrect());
            if (!isZeroSizedTy(member->DataTy())) {
                return false;
            }
        }
        return true;
    };
    return isZeroSizedTy(ty);
}

void CheckZeroSizedInoutArg(const FuncArg& arg, DiagnosticEngine& diag)
{
    // Invalid inout expressions and non-C types are diagnosed during type checking.
    if (!arg.withInout || !arg.expr->GetTy().IsCorrect() ||
        !Utils::In(arg.expr->astKind, {ASTKind::REF_EXPR, ASTKind::MEMBER_ACCESS})) {
        return;
    }
    if (arg.expr->GetTy()->IsMetCType() && IsZeroSizedTy(arg.expr->DataTy())) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_inout_modify_cstring_or_zerosized, arg, "zero-sized type");
    }
}

inline Range GetFuncBodyRange(const FuncBody& fb, const Type& type)
{
    if (auto begin = type.GetBegin(); !begin.IsZero()) {
        return MakeRange(begin, type.GetEnd());
    }
    auto fd = fb.funcDecl;
    CJC_NULLPTR_CHECK(fd);
    return MakeRange(fd->identifier);
}

bool IsStaticFuncOrPropOfNominalType(const Decl& target)
{
    return target.TestAttr(Attribute::STATIC) && target.IsFuncOrProp() && target.outerDecl != nullptr &&
        target.outerDecl->IsNominalDecl() && target.outerDecl->GetTy().IsCorrect();
}

// A static variable is loaded by CHIR directly from its global symbol (TranslateStaticTargetOrPackageMemberAccess),
// which ignores the qualified base expression, and the variable's type cannot depend on the enclosing generic
// parameters. So external generic parameters written in the qualification of a static variable, e.g. the 'T' in
// Box<T>.c, cannot leak into the lifted CFunc lambda and should match unqualified access. Enum constructors are
// also VarDecls but must stay rejected as they build the generic enum type.
bool IsStaticVarOfNominalType(const Decl& target)
{
    return target.astKind == ASTKind::VAR_DECL && target.TestAttr(Attribute::STATIC) &&
        !target.TestAttr(Attribute::ENUM_CONSTRUCTOR) && target.outerDecl != nullptr &&
        target.outerDecl->IsNominalDecl();
}

// Resolve the type used to access a static member. Explicit qualification keeps the written type, while
// unqualified access promotes the enclosing type when needed.
std::set<DataTy> ResolveStaticMemberParentTys(
    const ASTContext& ctx, TypeManager& typeManager, const NameReferenceExpr& nre, DataTy targetOuterTy)
{
    if (auto ma = DynamicCast<const MemberAccess*>(&nre); ma && ma->baseExpr && ma->baseExpr->GetTy().IsCorrect()) {
        // Explicit qualification must inspect the type as written. Promoting D<T> to a non-generic base P
        // would hide the external generic parameter that still appears in the lifted CFunc lambda.
        return {ma->baseExpr->GetTy().Ty()};
    }
    Promotion promote(typeManager);
    if (auto curDecl = GetCurInheritableDecl(ctx, nre.scopeName); curDecl && curDecl->GetTy().IsCorrect()) {
        auto promoted = promote.Promote(curDecl->GetTy().Ty(), targetOuterTy);
        if (!promoted.empty()) {
            return promoted;
        }
    }
    if (nre.matchedParentTy && nre.matchedParentTy.IsCorrect()) {
        return {nre.matchedParentTy.Ty()};
    }
    return {};
}

std::string GenericParamDisplayName(DataTy genericTy)
{
    if (!genericTy) {
        return {};
    }
    if (auto gen = DynamicCast<GenericsTy*>(genericTy); gen && gen->decl && !gen->decl->identifier.Empty()) {
        return gen->decl->identifier.Val();
    }
    return genericTy->String();
}

std::set<const GenericParamDecl*> CollectLambdaGenericParams(const LambdaExpr& le)
{
    std::set<const GenericParamDecl*> params;
    ConstWalker(&le, [&params](Ptr<const Node> node) {
        if (node->astKind == ASTKind::GENERIC_PARAM_DECL) {
            params.insert(static_cast<const GenericParamDecl*>(node.get()));
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
    return params;
}

std::set<std::string> CollectExternalGenericParamNames(
    DataTy ty, const std::set<const GenericParamDecl*>& internalParams)
{
    std::set<std::string> names;
    if (!ty || !ty->HasGeneric()) {
        return names;
    }
    for (auto& genericTy : ty->GetGenericTyArgs()) {
        auto genericDataTy = genericTy.Ty();
        if (!genericDataTy) {
            continue;
        }
        auto gen = DynamicCast<GenericsTy*>(genericDataTy);
        if (gen && gen->decl && internalParams.count(gen->decl) > 0) {
            continue;
        }
        names.emplace(GenericParamDisplayName(genericDataTy));
    }
    return names;
}

std::set<std::string> CollectExternalGenericParamNames(
    const std::set<DataTy>& tys, const std::set<const GenericParamDecl*>& internalParams)
{
    std::set<std::string> names;
    for (auto ty : tys) {
        names.merge(CollectExternalGenericParamNames(ty, internalParams));
    }
    return names;
}

std::set<std::string> CollectStaticMemberGenericParamNames(const ASTContext& ctx, TypeManager& typeManager,
    const NameReferenceExpr& nre, const Decl& target, const std::set<const GenericParamDecl*>& internalParams)
{
    auto decl = &target;
    if (auto fd = DynamicCast<const FuncDecl*>(decl); fd && fd->propDecl) {
        decl = fd->propDecl;
    }
    if (!IsStaticFuncOrPropOfNominalType(*decl)) {
        return {};
    }
    auto parentTys = ResolveStaticMemberParentTys(ctx, typeManager, nre, decl->outerDecl->DataTy());
    auto names = CollectExternalGenericParamNames(parentTys, internalParams);
    if (!names.empty()) {
        // Children of a diagnosed reference are skipped, so also collect external generic parameters
        // from explicit type arguments, e.g. Box<T>.s<U>().
        for (auto& type : nre.typeArguments) {
            if (type && type->GetTy().IsCorrect()) {
                names.merge(CollectExternalGenericParamNames(type->DataTy(), internalParams));
            }
        }
    }
    return names;
}

void DiagnoseGenericParamNames(DiagnosticEngine& diag, const Node& node, const std::set<std::string>& names)
{
    for (auto& name : names) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_cfunc_cannot_capture_generic, node, name);
    }
}

bool DiagnoseExternalGenericUseInNode(const ASTContext& ctx, TypeManager& typeManager, DiagnosticEngine& diag,
    Node& node, const std::set<const GenericParamDecl*>& internalParams)
{
    if (auto nre = DynamicCast<NameReferenceExpr*>(&node); nre && nre->GetTarget()) {
        if (IsStaticVarOfNominalType(*nre->GetTarget())) {
            // Skip the children so the generic parameters of the qualifying type are not diagnosed.
            // The qualification of a static variable contains no other construct to check.
            return true;
        }
        auto names = CollectStaticMemberGenericParamNames(ctx, typeManager, *nre, *nre->GetTarget(), internalParams);
        if (!names.empty()) {
            DiagnoseGenericParamNames(diag, *nre, names);
            return true;
        }
    }
    if (auto re = DynamicCast<RefExpr*>(&node); re) {
        if (auto target = re->GetTarget();
            target && target->astKind == ASTKind::VAR_DECL && target->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
            // An unqualified enum constructor inside its generic enum materializes the generic enum type.
            auto names = CollectExternalGenericParamNames(re->DataTy(), internalParams);
            if (!names.empty()) {
                DiagnoseGenericParamNames(diag, *re, names);
                return true;
            }
        }
        if (auto gpd = DynamicCast<GenericParamDecl*>(re->GetTarget()); gpd && internalParams.count(gpd) == 0) {
            auto name = !gpd->identifier.Empty() ? gpd->identifier.Val() : GenericParamDisplayName(re->DataTy());
            diag.DiagnoseRefactor(DiagKindRefactor::sema_cfunc_cannot_capture_generic, *re, name);
            return true;
        }
    }
    if (Is<Type>(node)) {
        auto names = CollectExternalGenericParamNames(node.DataTy(), internalParams);
        if (!names.empty()) {
            DiagnoseGenericParamNames(diag, node, names);
            return true;
        }
    }
    return false;
}

bool IsNestedCFuncLambda(const Node& node)
{
    auto le = DynamicCast<const LambdaExpr*>(&node);
    return le && le->GetTy().IsCorrect() && le->GetTy()->IsCFunc();
}
} // namespace

Attribute TypeChecker::TypeCheckerImpl::GetDefaultABI()
{
    // This should be consistent with BackendType. All BackendType should have a default ABI.
    static std::unordered_map<Triple::BackendType, Attribute> defaultABI = {
        {Triple::BackendType::CJNATIVE, Attribute::C}};
    if (defaultABI.find(backendType) != defaultABI.end()) {
        return defaultABI[backendType];
    }
    // Will only appear when the definitions between defaultABI and Triple::BackendType are inconsistent.
    return Attribute::C;
}

void TypeChecker::TypeCheckerImpl::SetForeignABIAttr(Decl& decl)
{
    // Will unify the judgment of foreign, foreign, C, and backend.
    // Update W/R in class Attribute.
    if (HasModifier(decl.modifiers, TokenKind::FOREIGN) && !Native::FFI::ArkTS::IsArkTSDecl(decl)) {
        auto defaultABI = GetDefaultABI();
        for (auto& anno : decl.annotations) {
            if (anno->kind == AnnotationKind::C) {
                defaultABI = Attribute::C;
            }
        }
        decl.EnableAttr(defaultABI);
    }
}

void TypeChecker::TypeCheckerImpl::CheckInvalidRefInCFunc(
    const ASTContext& ctx, const AST::RefExpr& re, const AST::Decl& target) const
{
    if (!IsInCFunc(ctx, re) || target.TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::ENUM_CONSTRUCTOR)) {
        return;
    }
    bool isNonStaticMember = !target.TestAttr(Attribute::STATIC) &&
        target.TestAnyAttr(Attribute::IN_CLASSLIKE, Attribute::IN_STRUCT, Attribute::IN_ENUM, Attribute::IN_EXTEND);
    if (isNonStaticMember) {
        diag.Diagnose(re, DiagKind::sema_cfunc_cannot_capture_this, "this");
    }
}

void TypeChecker::TypeCheckerImpl::CheckCFuncLambdaExternalGenerics(const ASTContext& ctx, AST::Node& node)
{
    Walker(&node, [&ctx, this](Ptr<Node> cur) {
        if (auto le = DynamicCast<LambdaExpr*>(cur); le && le->GetTy().IsCorrect() && le->GetTy()->IsCFunc()) {
            CheckCFuncLambdaBodyGenerics(ctx, *le);
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
}

void TypeChecker::TypeCheckerImpl::CheckCFuncLambdaBodyGenerics(const ASTContext& ctx, const AST::LambdaExpr& le)
{
    if (!le.funcBody || !le.funcBody->body) {
        return;
    }
    auto internalParams = CollectLambdaGenericParams(le);
    std::function<void(Node&)> analyze = [&](Node& root) {
        Walker walker(&root, [&](Ptr<Node> node) -> VisitAction {
            if (!node || CheckLegalityOfReferenceIsSkip(node) || IsNestedCFuncLambda(*node)) {
                // A nested CFunc lambda is checked by its own traversal against its own declared generics.
                return VisitAction::SKIP_CHILDREN;
            }
            if (auto expr = DynamicCast<Expr*>(node); expr && expr->desugarExpr) {
                analyze(*expr->desugarExpr);
                return VisitAction::SKIP_CHILDREN;
            }
            if (DiagnoseExternalGenericUseInNode(ctx, typeManager, diag, *node, internalParams)) {
                return VisitAction::SKIP_CHILDREN;
            }
            return VisitAction::WALK_CHILDREN;
        });
        walker.Walk();
    };
    analyze(*le.funcBody->body);
}

void TypeChecker::TypeCheckerImpl::CheckInvalidRefInCFunc(const ASTContext& ctx, const AST::RefExpr& re) const
{
    if (!IsInCFunc(ctx, re)) {
        return;
    }
    if (re.isThis) {
        diag.Diagnose(re, DiagKind::sema_cfunc_cannot_capture_this, "this");
    } else if (re.isSuper) {
        diag.Diagnose(re, DiagKind::sema_cfunc_cannot_capture_this, "super");
    }
}

bool TypeChecker::TypeCheckerImpl::IsInCFunc(const ASTContext& ctx, const AST::Node& node) const
{
    Symbol* curFuncSym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, node.scopeName);
    while (curFuncSym && curFuncSym->scopeName.length() > 0) {
        if (auto le = DynamicCast<LambdaExpr*>(curFuncSym->node);
            le && le->GetTy().IsCorrect() && le->GetTy()->IsCFunc()) {
            return true;
        }
        curFuncSym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, curFuncSym->scopeName);
    }
    return false;
}

void TypeChecker::TypeCheckerImpl::CheckCTypeMember(const Decl& decl)
{
    if (decl.astKind != ASTKind::VAR_DECL || Ty::IsInitialTy(decl.DataTy()) || decl.outerDecl == nullptr ||
        !decl.outerDecl->GetTy().IsCorrect()) {
        return;
    }
    if (decl.outerDecl->GetTy()->IsCStructType()) {
        const auto& vd = StaticCast<const VarDecl&>(decl);
        if (vd.GetTy()->IsUnit()) {
            diag.Diagnose(vd.identifier.Begin(), vd.type ? vd.type->end : vd.identifier.End(),
                DiagKind::sema_cstruct_cannot_have_unit_fields, vd.identifier.Val());
            return;
        }
        if (vd.GetTy()->IsMetCType()) {
            return;
        }
        diag.Diagnose(vd.identifier.Begin(), vd.type ? vd.type->end : vd.identifier.End(),
            DiagKind::sema_illegal_member_of_cstruct, vd.identifier.Val(), vd.outerDecl->identifier.Val());
    }
}

void TypeChecker::TypeCheckerImpl::CheckUnsafeInvoke(const CallExpr& ce)
{
    if (ce.resolvedFunction == nullptr || !ce.resolvedFunction->GetTy().IsCorrect() || !IsUnsafeBackend(backendType)) {
        return;
    }
    // Without --experimental an ArkTS declaration keeps its foreign spelling
    // but no wrapper is prepared; the unsafe rule must not pre-empt the gate
    // with a second user-facing diagnostic.
    if (Native::FFI::ArkTS::IsGatedArkTSDecl(*ce.resolvedFunction)) {
        return;
    }
    // A prepared @ArkTS wrapper keeps FOREIGN as its source identity but is an
    // ordinary Cangjie function: its calls do not need 'unsafe'. Generic and
    // preset declarations are still external and keep the requirement.
    if (!NeedsUnsafeContext(*ce.resolvedFunction)) {
        return;
    }
    if (!ce.TestAttr(Attribute::UNSAFE)) {
        diag.Diagnose(ce, DiagKind::sema_unsafe_function_invoke_failed);
    }
}

void TypeChecker::TypeCheckerImpl::CheckTryWithResourcesUnsafeInvoke(ASTContext& ctx, const TryExpr& te)
{
    if (te.TestAttr(Attribute::UNSAFE) || !IsUnsafeBackend(backendType)) {
        return;
    }
    for (auto& resource : te.resourceSpec) {
        if (!resource || !resource->GetTy().IsCorrect()) {
            continue;
        }
        for (const auto& name : {"close", "isClosed"}) {
            // A generic type parameter may have several upper bounds with same-name members of
            // different safety, so inspect every resolved candidate rather than the first one.
            auto funcs = FindResourceMemberFuncs(ctx, *resource, name);
            if (funcs.empty()) {
                // The resource type has already been checked to implement 'Resource', so failure to
                // resolve its member means the declaration is incomplete or erroneous. Treat the
                // call as unsafe instead of silently skipping the check.
                diag.Diagnose(te, DiagKind::sema_unsafe_function_invoke_failed);
                return;
            }
            for (auto func : funcs) {
                if (!func || !func->GetTy().IsCorrect() || NeedsUnsafeContext(*func)) {
                    diag.Diagnose(te, DiagKind::sema_unsafe_function_invoke_failed);
                    return;
                }
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckLegalityOfUnsafeAndInout(ASTContext& ctx, Node& root)
{
    Walker(&root, [this, &ctx](auto node) {
        CJC_ASSERT(node);
        if (node->astKind == ASTKind::CALL_EXPR) {
            CheckUnsafeInvoke(static_cast<const CallExpr&>(*node));
        } else if (node->astKind == ASTKind::TRY_EXPR) {
            CheckTryWithResourcesUnsafeInvoke(ctx, static_cast<const TryExpr&>(*node));
        } else if (node->astKind == ASTKind::FUNC_ARG) {
            CheckZeroSizedInoutArg(static_cast<const FuncArg&>(*node), diag);
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
}

void TypeChecker::TypeCheckerImpl::UnsafeCheck(const FuncBody& fb)
{
    // ArkTS declarations use the C-foreign spelling but not the C ABI: their
    // parameter types are ArkTS-mapped types (Option/Array/...), not C
    // types. The exemption therefore requires the C-foreign spelling on the
    // function itself (FOREIGN) and one of the two ArkTS shapes: its own
    // @ArkTS annotation (an @ArkTS foreign declaration) or an enclosing
    // @ArkTS foreign class/interface (the Sema equivalent of
    // IsArkTSForeignClassMember). An @ArkTS class that is not FOREIGN must
    // not exempt its foreign members from the C ABI checks.
    bool arktsDecl = fb.funcDecl && fb.funcDecl->TestAttr(Attribute::FOREIGN) &&
        (fb.funcDecl->HasAnno(AnnotationKind::ARKTS) ||
            (fb.funcDecl->outerDecl && fb.funcDecl->outerDecl->HasAnno(AnnotationKind::ARKTS) &&
                fb.funcDecl->outerDecl->TestAttr(Attribute::FOREIGN)));
    if (fb.funcDecl && !arktsDecl && !Native::FFI::ArkTS::IsGatedArkTSDecl(*fb.funcDecl) &&
        (fb.funcDecl->TestAttr(Attribute::FOREIGN) || fb.funcDecl->TestAttr(Attribute::C))) {
        CJC_ASSERT(!fb.paramLists.empty() && "function body's param list cannot be empty!");
        for (auto& arg : fb.paramLists[0]->params) {
            CheckCFuncParam(*arg);
        }
        CJC_NULLPTR_CHECK(fb.retType);
        if (!fb.retType->GetTy().IsCorrect()) {
            return;
        }
        if (fb.retType->GetTy().IsLocalType()) {
            DiagExpectedDataType(*fb.retType);
            return;
        }
        if (!fb.retType->GetTy()->IsMetCType()) {
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_cfunc_return_type, *fb.retType,
                GetFuncBodyRange(fb, *fb.retType));
            builder.AddNote("return type is " + fb.retType->GetTy().String());
        } else if (Is<VArrayTy>(fb.retType->DataTy())) {
            // VArray not allowed as CFunc return type.
            diag.DiagnoseRefactor(
                DiagKindRefactor::sema_varray_in_cfunc, *fb.retType, GetFuncBodyRange(fb, *fb.retType));
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckCFuncParam(const AST::FuncParam& fp)
{
    if (!fp.GetTy().IsCorrect()) {
        return;
    }
    if (fp.isNamedParam) {
        diag.Diagnose(fp, DiagKind::sema_cfunc_cannot_have_named_args);
    }
    if (fp.GetTy().IsLocalType()) {
        if (fp.type) {
            DiagExpectedDataType(*fp.type);
        } else {
            DiagExpectedDataType(fp);
        }
        return;
    }
    if (fp.GetTy()->IsUnit()) {
        diag.Diagnose(fp.identifier.Begin(), fp.type->end, DiagKind::sema_cfunc_cannot_have_unit_args);
    } else if (!fp.GetTy()->IsMetCType()) {
        diag.Diagnose(fp.identifier.Begin(), fp.type->end, DiagKind::sema_invalid_cfunc_arg_type);
    }
}

void TypeChecker::TypeCheckerImpl::CheckCFuncParamType(const AST::Type& type)
{
    if (!type.GetTy().IsCorrect()) {
        return;
    }
    if (type.GetTy().IsLocalType()) {
        DiagExpectedDataType(type);
        return;
    }
    if (type.GetTy()->IsUnit()) {
        diag.Diagnose(type.begin, type.end, DiagKind::sema_cfunc_cannot_have_unit_args);
    } else if (!type.GetTy()->IsMetCType()) {
        diag.Diagnose(type.begin, type.end, DiagKind::sema_invalid_cfunc_arg_type);
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckAnnoForCFFI(Decl& decl)
{
    if (HasModifier(decl.modifiers, TokenKind::FOREIGN) && !decl.HasAnno(AnnotationKind::C) &&
        !decl.HasAnno(AnnotationKind::ARKTS)) {
        // Check node.
        auto modifier = decl.modifiers.crbegin();
        if (decl.astKind == ASTKind::CLASS_DECL) {
            diag.Diagnose(*modifier, DiagKind::sema_unexpected_wrapper, "class declaration");
        }
        if (decl.astKind == ASTKind::INTERFACE_DECL) {
            diag.Diagnose(*modifier, DiagKind::sema_unexpected_wrapper, "interface declaration");
        }
        if (decl.astKind == ASTKind::ENUM_DECL) {
            diag.Diagnose(*modifier, DiagKind::sema_unexpected_wrapper, "enum declaration");
        }
        // Will be merged with sema_unexpected_wrapper.
        if (decl.astKind == ASTKind::VAR_DECL) {
            diag.Diagnose(decl, DiagKind::sema_native_var_error);
        }
    }
    auto isAnnoC = [](const OwnedPtr<Annotation>& anno) { return anno->kind == AnnotationKind::C; };
    auto found = std::find_if(decl.annotations.begin(), decl.annotations.end(), isAnnoC);
    if (found != decl.annotations.end()) {
        decl.EnableAttr(Attribute::C);
        if (auto fd = DynamicCast<FuncDecl*>(&decl); fd && fd->funcBody) {
            fd->funcBody->EnableAttr(Attribute::C);
        }
    }
    for (auto& anno : decl.annotations) {
        auto annoCheckMap = GetAnnoCheckMap();
        auto checkerIt = annoCheckMap.find(anno->kind);
        if (checkerIt!= annoCheckMap.end()) {
            checkerIt->second(decl, *anno, diag);
        }
    }

    if (decl.astKind == ASTKind::FUNC_DECL && !Native::FFI::ArkTS::IsArkTSDecl(decl)) {
        if (decl.TestAttr(AST::Attribute::FOREIGN)) {
            decl.EnableAttr(Attribute::NO_MANGLE);
        }
        if (auto fd = StaticCast<FuncDecl*>(&decl); fd && fd->TestAttr(Attribute::FOREIGN)) {
            fd->linkage = Linkage::INTERNAL;
        }
    }
}
