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
    std::unordered_map<DataTy, bool> cache;
    std::function<bool(DataTy)> isZeroSizedTy = [&](DataTy ty) {
        if (ty->IsUnitOrNothing()) {
            return true;
        }
        if (auto array = DynamicCast<VArrayTy*>(ty)) {
            return array->size == 0 || isZeroSizedTy(array->typeArgs[0].Ty());
        }
        if (!ty->IsStruct()) {
            return false;
        }
        // Treat an active recursion as non-empty, but reuse the completed result for sibling fields.
        if (auto [it, inserted] = cache.emplace(ty, false); !inserted) {
            return it->second;
        }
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
        cache[ty] = true;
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
    if (!le.funcBody) {
        return params;
    }
    ConstWalker(le.funcBody.get(), [&params](Ptr<const Node> node) {
        if (node->astKind == ASTKind::GENERIC_PARAM_DECL) {
            auto gpd = static_cast<const GenericParamDecl*>(node.get());
            params.insert(gpd);
            if (auto gen = DynamicCast<const GenericsTy*>(gpd->DataTy()); gen && gen->decl) {
                params.insert(gen->decl);
            }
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

std::set<std::string> CollectExternalGenericParamNames(
    const std::vector<Ptr<Ty>>& tys, const std::set<const GenericParamDecl*>& internalParams)
{
    std::set<std::string> names;
    for (auto ty : tys) {
        names.merge(CollectExternalGenericParamNames(ty, internalParams));
    }
    return names;
}

std::set<std::string> CollectExternalGenericParamNames(
    const std::vector<OwnedPtr<Type>>& typeArgs, const std::set<const GenericParamDecl*>& internalParams)
{
    std::set<std::string> names;
    for (const auto& type : typeArgs) {
        if (type && type->GetTy().IsCorrect()) {
            names.merge(CollectExternalGenericParamNames(type->DataTy(), internalParams));
        }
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
        // from explicit and inferred type arguments, e.g. Box<T>.s<U>() or Box<T>.s(x).
        names.merge(CollectExternalGenericParamNames(nre.typeArguments, internalParams));
        names.merge(CollectExternalGenericParamNames(nre.instTys, internalParams));
    }
    return names;
}

void DiagnoseGenericParamNames(
    DiagnosticEngine& diag, const Node& node, const std::set<std::string>& names, std::set<std::string>& reportedNames)
{
    for (auto& name : names) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_cfunc_cannot_capture_generic, node, name);
        reportedNames.insert(name);
    }
}

bool HasExplicitExternalGenericBaseTypeArgs(
    const NameReferenceExpr& nre, const std::set<const GenericParamDecl*>& internalParams)
{
    auto ma = DynamicCast<const MemberAccess*>(&nre);
    auto baseNre =
        ma && ma->baseExpr ? DynamicCast<const NameReferenceExpr*>(&UnwrapParenExpr(*ma->baseExpr)) : nullptr;
    return baseNre && !baseNre->typeArguments.empty() &&
        !CollectExternalGenericParamNames(baseNre->typeArguments, internalParams).empty();
}

bool DiagnoseExternalGenericUseInNameRef(const ASTContext& ctx, TypeManager& typeManager, DiagnosticEngine& diag,
    NameReferenceExpr& nre, const std::set<const GenericParamDecl*>& internalParams,
    std::set<std::string>& reportedNames)
{
    auto target = nre.GetTarget();
    if (!target) {
        return false;
    }
    if (IsStaticVarOfNominalType(*target)) {
        // Skip the children so the generic parameters of the qualifying type are not diagnosed.
        // The qualification of a static variable contains no other construct to check.
        return true;
    }
    if (auto names = CollectStaticMemberGenericParamNames(ctx, typeManager, nre, *target, internalParams);
        !names.empty()) {
        DiagnoseGenericParamNames(diag, nre, names, reportedNames);
        return true;
    }
    if (target->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
        // An enum constructor (parameterless VarDecl or payload FuncDecl, qualified or unqualified)
        // materializes the generic enum type even when type arguments are omitted or inferred.
        if (HasExplicitExternalGenericBaseTypeArgs(nre, internalParams)) {
            return false;
        }
        if (auto enumNames = CollectExternalGenericParamNames(nre.DataTy(), internalParams); !enumNames.empty()) {
            DiagnoseGenericParamNames(diag, nre, enumNames, reportedNames);
            return true;
        }
    }
    if (auto gpd = DynamicCast<GenericParamDecl*>(target); gpd && internalParams.count(gpd) == 0) {
        auto name = !gpd->identifier.Empty() ? gpd->identifier.Val() : GenericParamDisplayName(nre.DataTy());
        DiagnoseGenericParamNames(diag, nre, {name}, reportedNames);
        return true;
    }
    if (nre.typeArguments.empty()) {
        if (auto instNames = CollectExternalGenericParamNames(nre.instTys, internalParams); !instNames.empty()) {
            DiagnoseGenericParamNames(diag, nre, instNames, reportedNames);
            return !Is<MemberAccess>(nre);
        }
    }
    return false;
}

bool DiagnoseExternalGenericUseInNode(const ASTContext& ctx, TypeManager& typeManager, DiagnosticEngine& diag,
    Node& node, const std::set<const GenericParamDecl*>& internalParams, std::set<std::string>& reportedNames)
{
    if (auto nre = DynamicCast<NameReferenceExpr*>(&node)) {
        return DiagnoseExternalGenericUseInNameRef(ctx, typeManager, diag, *nre, internalParams, reportedNames);
    }
    if (auto al = DynamicCast<ArrayLit*>(&node); al && al->children.empty()) {
        if (auto names = CollectExternalGenericParamNames(al->DataTy(), internalParams); !names.empty()) {
            DiagnoseGenericParamNames(diag, *al, names, reportedNames);
            return true;
        }
    }
    if (Is<Type>(node)) {
        if (auto names = CollectExternalGenericParamNames(node.DataTy(), internalParams); !names.empty()) {
            DiagnoseGenericParamNames(diag, node, names, reportedNames);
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

const Node& SelectNonZeroTypeDiagNode(const Type* type, const Node& fallback)
{
    if (type && !type->begin.IsZero()) {
        return *type;
    }
    return fallback;
}

void CheckCFuncLambdaParamGenerics(DiagnosticEngine& diag, const FuncBody& funcBody,
    const std::set<const GenericParamDecl*>& internalParams, std::set<std::string>& reportedNames)
{
    for (const auto& paramList : funcBody.paramLists) {
        if (!paramList) {
            continue;
        }
        for (const auto& param : paramList->params) {
            if (!param || !param->GetTy().IsCorrect()) {
                continue;
            }
            auto names = CollectExternalGenericParamNames(param->DataTy(), internalParams);
            if (!names.empty()) {
                DiagnoseGenericParamNames(
                    diag, SelectNonZeroTypeDiagNode(param->type.get(), *param), names, reportedNames);
            }
        }
    }
}

void CheckCFuncLambdaReturnGenerics(DiagnosticEngine& diag, const LambdaExpr& le,
    const std::set<const GenericParamDecl*>& internalParams, std::set<std::string>& reportedNames)
{
    auto funcTy = DynamicCast<FuncTy*>(le.DataTy());
    if (!funcTy || !funcTy->retTy.IsCorrect()) {
        return;
    }
    auto retNames = CollectExternalGenericParamNames(funcTy->retTy.Ty(), internalParams);
    for (const auto& reported : reportedNames) {
        retNames.erase(reported);
    }
    if (!retNames.empty()) {
        DiagnoseGenericParamNames(
            diag, SelectNonZeroTypeDiagNode(le.funcBody->retType.get(), le), retNames, reportedNames);
    }
}

struct CFuncBodyGenericChecker {
    const ASTContext& ctx;
    TypeManager& typeManager;
    DiagnosticEngine& diag;
    const std::set<const GenericParamDecl*>& internalParams;
    std::set<std::string>& reportedNames;
    std::function<bool(Ptr<Node>)> shouldSkip;
    unsigned walkerId{Walker::GetNextWalkerID()};

    void Analyze(Node& root)
    {
        Walker(&root, walkerId, [this](Ptr<Node> node) -> VisitAction { return VisitNode(node); }).Walk();
    }

    VisitAction VisitNode(Ptr<Node> node)
    {
        if (!node || shouldSkip(node) || IsNestedCFuncLambda(*node)) {
            // A nested CFunc lambda is checked by its own traversal against its own declared generics.
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto expr = DynamicCast<Expr*>(node); expr && expr->desugarExpr) {
            Analyze(*expr->desugarExpr);
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto pe = DynamicCast<PointerExpr*>(node)) {
            return VisitPointerExpr(*pe);
        }
        if (auto ae = DynamicCast<ArrayExpr*>(node)) {
            return VisitArrayExpr(*ae);
        }
        if (auto al = DynamicCast<ArrayLit*>(node); al && !al->children.empty()) {
            return VisitNonEmptyArrayLit(*al);
        }
        if (DiagnoseExternalGenericUseInNode(ctx, typeManager, diag, *node, internalParams, reportedNames)) {
            return VisitAction::SKIP_CHILDREN;
        }
        return VisitAction::WALK_CHILDREN;
    }

    bool DiagnoseExplicitPointerTypeArgs(PointerExpr& pe)
    {
        auto ce = pe.sourceExpr ? DynamicCast<CallExpr*>(&UnwrapParenExpr(*pe.sourceExpr)) : nullptr;
        if (!ce || !ce->baseFunc) {
            return false;
        }
        auto& baseFunc = UnwrapParenExpr(*ce->baseFunc);
        auto typeArgs = baseFunc.GetTypeArgs();
        if (typeArgs.empty()) {
            return false;
        }
        bool diagnosed = false;
        for (auto& typeArg : typeArgs) {
            if (!typeArg || !typeArg->GetTy().IsCorrect()) {
                continue;
            }
            auto names = CollectExternalGenericParamNames(typeArg->DataTy(), internalParams);
            if (!names.empty()) {
                const Node& diagNode = typeArg->TestAttr(Attribute::COMPILER_ADD)
                    ? SelectNonZeroTypeDiagNode(nullptr, baseFunc)
                    : SelectNonZeroTypeDiagNode(typeArg.get(), pe);
                DiagnoseGenericParamNames(diag, diagNode, names, reportedNames);
                diagnosed = true;
            }
        }
        return diagnosed;
    }

    VisitAction VisitPointerExpr(PointerExpr& pe)
    {
        if (!DiagnoseExplicitPointerTypeArgs(pe)) {
            auto names = CollectExternalGenericParamNames(pe.DataTy(), internalParams);
            if (!names.empty()) {
                DiagnoseGenericParamNames(diag, SelectNonZeroTypeDiagNode(pe.type.get(), pe), names, reportedNames);
            }
        }
        if (pe.arg) {
            Analyze(*pe.arg);
        }
        return VisitAction::SKIP_CHILDREN;
    }

    VisitAction VisitArrayExpr(ArrayExpr& ae)
    {
        auto names = CollectExternalGenericParamNames(ae.DataTy(), internalParams);
        if (!names.empty()) {
            DiagnoseGenericParamNames(diag, SelectNonZeroTypeDiagNode(ae.type.get(), ae), names, reportedNames);
        }
        for (auto& arg : ae.args) {
            if (arg) {
                Analyze(*arg);
            }
        }
        return VisitAction::SKIP_CHILDREN;
    }

    VisitAction VisitNonEmptyArrayLit(ArrayLit& al)
    {
        for (auto& child : al.children) {
            if (child) {
                Analyze(*child);
            }
        }
        auto names = CollectExternalGenericParamNames(al.DataTy(), internalParams);
        for (const auto& reported : reportedNames) {
            names.erase(reported);
        }
        if (!names.empty()) {
            DiagnoseGenericParamNames(diag, al, names, reportedNames);
        }
        return VisitAction::SKIP_CHILDREN;
    }
};
void CheckCFuncDeclReturnType(DiagnosticEngine& diag, const FuncBody& fb)
{
    auto range = GetFuncBodyRange(fb, *fb.retType);
    if (!fb.retType->GetTy()->IsMetCType()) {
        auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_cfunc_return_type, *fb.retType, range);
        builder.AddNote("return type is " + fb.retType->GetTy().String());
    } else if (fb.retType->GetTy()->HasGeneric()) {
        auto builder =
            diag.DiagnoseRefactor(DiagKindRefactor::sema_cfunc_type_cannot_be_generic, *fb.retType, range, "return");
        builder.AddNote("return type is " + fb.retType->GetTy().String());
    } else if (Is<VArrayTy>(fb.retType->DataTy())) {
        // VArray not allowed as CFunc return type.
        diag.DiagnoseRefactor(DiagKindRefactor::sema_varray_in_cfunc, *fb.retType, range);
    }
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
    unsigned id = Walker::GetNextWalkerID();
    std::function<void(Node&)> walk = [&](Node& root) {
        Walker(&root, id, [&](Ptr<Node> cur) -> VisitAction {
            if (!cur || CheckLegalityOfReferenceIsSkip(cur)) {
                return VisitAction::SKIP_CHILDREN;
            }
            if (auto expr = DynamicCast<Expr*>(cur); expr && expr->desugarExpr) {
                walk(*expr->desugarExpr);
                return VisitAction::SKIP_CHILDREN;
            }
            if (auto le = DynamicCast<LambdaExpr*>(cur); le && le->GetTy().IsCorrect() && le->GetTy()->IsCFunc()) {
                CheckCFuncLambdaBodyGenerics(ctx, *le);
            }
            return VisitAction::WALK_CHILDREN;
        }).Walk();
    };
    walk(node);
}

void TypeChecker::TypeCheckerImpl::CheckCFuncLambdaBodyGenerics(const ASTContext& ctx, const AST::LambdaExpr& le)
{
    if (!le.funcBody || !le.funcBody->body) {
        return;
    }
    auto internalParams = CollectLambdaGenericParams(le);
    std::set<std::string> reportedNames;

    // Step A: Check lambda parameter types (explicit or inferred, e.g. CPointer<T>).
    CheckCFuncLambdaParamGenerics(diag, *le.funcBody, internalParams, reportedNames);

    // Step B: Walk the lambda body.
    auto shouldSkip = [this](Ptr<Node> node) {
        return CheckLegalityOfReferenceIsSkip(node);
    };
    CFuncBodyGenericChecker{ctx, typeManager, diag, internalParams, reportedNames, shouldSkip}.Analyze(
        *le.funcBody->body);

    // Step C: Fallback check on the lambda's return type (e.g. `{ => throw Exception() }` with target
    // `CFunc<() -> CPointer<T>>` where the body has no expression carrying `T`).
    CheckCFuncLambdaReturnGenerics(diag, le, internalParams, reportedNames);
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

bool TypeChecker::TypeCheckerImpl::IsInCFunc(const ASTContext& ctx, const AST::RefExpr& re) const
{
    Symbol* curFuncSym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, re.scopeName);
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

void TypeChecker::TypeCheckerImpl::CheckResourceCleanupCalls(ASTContext& ctx, const TryExpr& te)
{
    // An unsafe context permits unsafe calls, but the cleanup methods must still be accessible.
    const bool checkSafety = !te.TestAttr(Attribute::UNSAFE) && IsUnsafeBackend(backendType);
    for (auto& resource : te.resourceSpec) {
        if (!resource || !resource->GetTy().IsCorrect()) {
            continue;
        }
        for (const auto& name : {"close", "isClosed"}) {
            auto funcs = FindResourceMemberFuncs(ctx, *resource, name);
            if (funcs.empty()) {
                DiagnoseInaccessibleResourceMember(*resource, name);
                break;
            }
            // Different upper bounds may provide same-name members with different safety.
            if (checkSafety && Utils::In(funcs, [](auto func) {
                return func->GetTy().IsCorrect() && NeedsUnsafeContext(*func);
            })) {
                diag.Diagnose(te, DiagKind::sema_unsafe_function_invoke_failed);
                return;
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
            CheckResourceCleanupCalls(ctx, static_cast<const TryExpr&>(*node));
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
        CheckCFuncDeclReturnType(diag, fb);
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
    } else if (fp.GetTy()->HasGeneric()) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_cfunc_type_cannot_be_generic, fp,
            MakeRange(fp.identifier.Begin(), fp.type->end), "parameter");
    }
}

void TypeChecker::TypeCheckerImpl::CheckCFuncParamType(const AST::Type& type, AST::ModalTy ty)
{
    if (!ty.IsCorrect()) {
        return;
    }
    if (ty.IsLocalType()) {
        DiagExpectedDataType(type);
        return;
    }
    if (ty->IsUnit()) {
        diag.Diagnose(type.begin, type.end, DiagKind::sema_cfunc_cannot_have_unit_args);
    } else if (!ty->IsMetCType()) {
        diag.Diagnose(type.begin, type.end, DiagKind::sema_invalid_cfunc_arg_type);
    } else if (ty->HasGeneric()) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_cfunc_type_cannot_be_generic, type, "parameter");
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
