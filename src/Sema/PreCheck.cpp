// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the TypeChecker related classes.
 */

#include "CJMP/MPTypeCheckerImpl.h"
#include "Diags.h"
#include "JoinAndMeet.h"
#include "SearchSymbol.h"
#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"

#include "NativeFFI/ArkTS/ArkTSInterop.h"

#include <unordered_map>
#include <unordered_set>

#include "cangjie/AST/ASTContext.h"
#include "cangjie/AST/Clone.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/Node.h"
#include "cangjie/AST/Types.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Frontend/CompilerInstance.h"
#include "cangjie/Utils/CheckUtils.h"
#include "cangjie/Utils/Utils.h"
#include "cangjie/Utils/ProfileRecorder.h"

using namespace Cangjie;
using namespace TypeCheckUtil;
using namespace AST;
using namespace Sema;

namespace {
std::string ConstructDiagInfoForCycle(const Decl& root, const std::deque<Ptr<Decl>>& path)
{
    bool cycle{false};
    std::string str;
    for (auto& i : path) {
        CJC_NULLPTR_CHECK(i);
        if (i == &root) {
            cycle = true;
        }
        if (!cycle) {
            continue;
        }
        i->EnableAttr(Attribute::IN_REFERENCE_CYCLE);
        str += i->identifier + "->";
    }
    str += root.identifier;
    return str;
}

void MarkInvalidInheritanceForNonClassLike(InheritableDecl& id)
{
    CJC_ASSERT(!id.IsClassLikeDecl());
    for (auto& type : id.inheritedTypes) {
        if (auto decl = Ty::GetDeclPtrOfTy(type->DataTy()); decl && !decl->IsClassLikeDecl()) {
            // Non-classlike decl cannot inherit non-classlike decl, add mark avoid invalid type substitution.
            id.EnableAttr(Attribute::IN_REFERENCE_CYCLE);
        }
    }
}

TypeSubst GetSubstituteMap(const TypeManager& tyMgr, const FuncDecl& decl1, const FuncDecl& decl2)
{
    // Generate typeMapping from the 'decl1' to the 'decl2'.
    TypeSubst substituteMap = tyMgr.GenerateGenericMappingFromGeneric(decl1, decl2);
    // Notice: these two functions must be in the same composite type or its extend, should make sure by call side.
    if (decl1.outerDecl && decl2.outerDecl) {
        // Generate typeMapping from the outerDecl of 'decl1' to the outerDecl of 'decl2'.
        auto parentMap = tyMgr.GenerateGenericMappingFromGeneric(*decl1.outerDecl, *decl2.outerDecl);
        substituteMap.merge(parentMap);
    }
    return substituteMap;
}

/**
 * Find whether the declMap in current context @p ctx has declaration of @p names and astKind @p target.
 * Note that names is a pair of type <string, string>, whose first element is the declaration name and the second
 * element is the name of the scope it locates, which is the key of declMap.
 */
bool FindASTKindInDeclMap(const ASTContext& ctx, const Names& names, const ASTKind target)
{
    auto decls = ctx.GetDeclsByName(names);
    for (auto decl : decls) {
        if (decl->astKind == target) {
            return true;
        }
    }
    return false;
}

/**
 * Check recursively in upper bounds when the typeArg is another generic parameter.
 * NOTE: Only generic param decls which defined for same declaration may be used recursively.
 * For example: error should be report when T < Option<U>, U <: T since Option is not class/interface.
 */
bool IsGenericParamExistInUpperBounds(GenericsTy& gTy, DataTy upper)
{
    // If exist any invalid ty, we can skip checking.
    if (!Ty::IsTyCorrect(upper)) {
        return false;
    }
    CJC_NULLPTR_CHECK(gTy.decl);
    std::unordered_set<DataTy> visited{&gTy};
    std::queue<DataTy> q;
    q.push(upper);
    while (!q.empty()) {
        auto curTy = q.front();
        q.pop();
        if (curTy == &gTy) {
            return true;
        }
        if (auto [_, success] = visited.emplace(curTy); !success) {
            continue;
        }
        for (auto arg : curTy->typeArgs) {
            CJC_ASSERT(arg);
            if (!arg->IsGeneric()) {
                q.push(arg.Ty());
                continue;
            }
            auto genericTy = RawStaticCast<GenericsTy*>(arg.Ty());
            if (genericTy == &gTy) {
                return true;
            }
            // If genericTys are not belong to same declaration, the self recursion must not exists.
            CJC_NULLPTR_CHECK(genericTy->decl);
            if (genericTy->decl->outerDecl != gTy.decl->outerDecl) {
                continue;
            }
            for (auto& it : genericTy->upperBounds) {
                CJC_NULLPTR_CHECK(it);
                q.push(it);
            }
        }
    }
    return false;
}

bool AreUpperBoundsDirectlyRecursive(std::set<Ptr<GenericsTy>> visitedGenerics, DataTy upperBound)
{
    if (!upperBound->IsGeneric()) {
        return false;
    }
    auto genericTy = RawStaticCast<GenericsTy*>(upperBound.get());
    if (visitedGenerics.find(genericTy) != visitedGenerics.end()) {
        return true;
    }
    visitedGenerics.insert(genericTy);
    for (auto& it : genericTy->upperBounds) {
        CJC_NULLPTR_CHECK(it);
        if (AreUpperBoundsDirectlyRecursive(visitedGenerics, it)) {
            return true;
        }
    }
    return false;
}

void CreateGenericConstraints(Generic& generic)
{
    for (auto& param : generic.typeParameters) {
        auto genericTy = DynamicCast<GenericsTy*>(param->DataTy());
        if (genericTy == nullptr) {
            continue;
        }
        std::set<ModalTy> modalUpperBounds;
        std::set<ModalTy, CmpTyByNameModal> sortedUpperTys;
        for (auto& ub : genericTy->upperBounds) {
            modalUpperBounds.insert(ModalTy{ub});
            sortedUpperTys.insert(ModalTy{ub});
        }
        generic.assumptionCollection.emplace(genericTy, std::move(modalUpperBounds));
        auto gc = MakeOwnedNode<GenericConstraint>();
        CopyBasicInfo(&generic, gc.get());
        // Sort upper bound tys. To ensure the compiler added upperBounds are in stable order.
        for (auto& it : sortedUpperTys) {
            auto sub = MakeOwnedNode<RefType>();
            sub->SetTy({genericTy});
            CopyBasicInfo(&generic, sub.get());
            auto upper = MakeOwnedNode<RefType>();
            upper->SetTy(it);
            CopyBasicInfo(&generic, upper.get());
            gc->type = std::move(sub);
            gc->upperBounds.push_back(std::move(upper));
        }
        if (!gc->upperBounds.empty()) {
            generic.genericConstraints.push_back(std::move(gc));
        }
    }
}

// Type parameters and direct members share a scope level even though the collector uses separate scopes.
void CheckGenericMemberNames(DiagnosticEngine& diag, const InheritableDecl& decl)
{
    auto generic = decl.GetGeneric();
    if (!generic) {
        return;
    }
    auto checkMember = [&](const OwnedPtr<Decl>& member) {
        for (const auto& param : generic->typeParameters) {
            if (member->identifier == param->identifier && param->identifier != WILDCARD_CHAR) {
                DiagRedefinitionWithFoundNode(diag, *member, *param);
                break;
            }
        }
    };
    for (const auto& member : decl.GetMemberDecls()) {
        checkMember(member);
    }
    if (auto ed = DynamicCast<const EnumDecl*>(&decl)) {
        for (const auto& ctor : ed->constructors) {
            checkMember(ctor);
        }
    }
}

inline std::string GetNormalizedName(const Symbol& sym)
{
    // Deserialized `static init()` identifier is "static.init".
    // But duplication conflict need to be reported with just parsed `static init()` with identifier "init".
    bool isStaticConstructor = sym.node->TestAttr(Attribute::STATIC) && sym.node->TestAttr(Attribute::CONSTRUCTOR);
    return isStaticConstructor && sym.name == "static.init" ? "init" : sym.name;
}

bool HasProductSpecific(const std::vector<Ptr<Decl>>& decls)
{
    return std::any_of(decls.begin(), decls.end(), [](const Ptr<Decl>& d) {
        return d->TestAttr(Attribute::SPECIFIC) && d->curFile && !d->curFile->TestAttr(Attribute::FROM_COMMON_PART);
    });
}

// Whether two same-name declarations may coexist: a private global in another file, a common/specific
// pair across common parts, or two common-part declarations resolved by a product specific declaration.
bool CanCoexist(const Decl& cur, const Decl& prev, bool hasProductSpecific)
{
    bool privateGlobalInDifferentFile = cur.TestAttr(Attribute::GLOBAL, Attribute::PRIVATE) &&
        prev.TestAttr(Attribute::GLOBAL, Attribute::PRIVATE) && cur.curFile != prev.curFile;
    bool bothFromCommonPart =
        cur.TestAttr(Attribute::FROM_COMMON_PART) && prev.TestAttr(Attribute::FROM_COMMON_PART);
    bool oneIsFromCommonPart = cur.TestAttr(Attribute::FROM_COMMON_PART) != prev.TestAttr(Attribute::FROM_COMMON_PART);
    bool multiPlat = oneIsFromCommonPart && cur.TestAttr(Cangjie::AST::Attribute::COMMON) &&
        prev.TestAttr(Attribute::SPECIFIC);
    multiPlat = multiPlat ||
        (oneIsFromCommonPart && cur.TestAttr(Attribute::SPECIFIC) && prev.TestAttr(Attribute::COMMON));
    return privateGlobalInDifferentFile || multiPlat || (bothFromCommonPart && hasProductSpecific);
}
} // namespace

void TypeChecker::TypeCheckerImpl::CheckRedefinition(ASTContext& ctx)
{
    std::vector<Symbol*> syms;
    auto enableMacroInLSP = ci->invocation.globalOptions.enableMacroInLSP;
    std::function<VisitAction(Ptr<Node>)> collector = [this, &ctx, &syms, &collector, &enableMacroInLSP](auto node) {
        if (auto type = DynamicCast<InheritableDecl>(node); type && !ctx.curPackage->TestAttr(Attribute::TOOL_ADD)) {
            CheckGenericMemberNames(diag, *type);
        }
        // Collect all decls with symbol, except decls that do not have name.
        static std::vector<ASTKind> ignoredKinds = {
            ASTKind::PRIMARY_CTOR_DECL, ASTKind::EXTEND_DECL, ASTKind::VAR_WITH_PATTERN_DECL};
        if (auto decl = DynamicCast<Decl*>(node); decl && !decl->TestAttr(Attribute::IS_BROKEN) && decl->symbol &&
            !Utils::In(decl->astKind, ignoredKinds) && decl->identifier != WILDCARD_CHAR) {
            syms.emplace_back(decl->symbol);
        }
        if (enableMacroInLSP && node->astKind == ASTKind::FILE) {
            auto file = StaticAs<ASTKind::FILE>(node);
            // Walk decls in macrocall to find references, for lsp.
            for (auto& it : file->originalMacroCallNodes) {
                Walker(it.get(), collector).Walk();
            }
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(ctx.curPackage, collector).Walk();

    CheckRedefinitionInDeclHelper(ctx, syms);
    CheckConflictDeclWithSubPackage(*ctx.curPackage);
}

void TypeChecker::TypeCheckerImpl::CollectDeclMapAndCheckRedefinitionForOneSymbol(
    ASTContext& ctx, const Symbol& sym, const Names& names)
{
    CJC_NULLPTR_CHECK(sym.node);
    // 1. Duplicate decl with wildcard pattern is allowed.
    bool isWildCard = false;
    if (auto vwp = AST::As<ASTKind::VAR_WITH_PATTERN_DECL>(sym.node); vwp && vwp->irrefutablePattern != nullptr) {
        isWildCard = vwp->irrefutablePattern->astKind == ASTKind::WILDCARD_PATTERN;
    }
    // 2. Function redefinition will not be checked in this phase.
    bool funcOverloading = sym.astKind == ASTKind::FUNC_DECL && (FindASTKindInDeclMap(ctx, names, ASTKind::FUNC_DECL));
    // 3. Macro function redefinition will not be checked in this phase
    bool macroOverloading = sym.node->IsMacroCallNode() ||
        (sym.astKind == ASTKind::MACRO_DECL && (FindASTKindInDeclMap(ctx, names, ASTKind::MACRO_DECL)));
    auto currDecl = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, sym.scopeName);
    // 4. VarDecl and FuncDecl as constructor in enumDecl can overload, other's not.
    bool isEnumConstructor = currDecl && currDecl->astKind == ASTKind::ENUM_DECL &&
        sym.node->TestAttr(Attribute::ENUM_CONSTRUCTOR) && !FindASTKindInDeclMap(ctx, names, sym.astKind);
    // 5. Constructor and main entry will not conflict with none function decls.
    //    Function confliction will be checked later.
    bool propOverloading = sym.astKind == ASTKind::PROP_DECL &&
        (FindASTKindInDeclMap(ctx, names, ASTKind::PROP_DECL));
    bool ignoredHere = isWildCard || funcOverloading || macroOverloading || isEnumConstructor ||
        propOverloading || sym.node->TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::MAIN_ENTRY);
    if (ignoredHere) {
        ctx.AddDeclName(names, StaticCast<Decl>(*sym.node));
        return;
    }
    auto found = ctx.GetDeclsByName(names);
    bool hasProductSpecific = HasProductSpecific(found);
    for (auto prev : found) {
        if (!CanCoexist(StaticCast<Decl>(*sym.node), *prev, hasProductSpecific)) {
            DiagRedefinitionWithFoundNode(diag, StaticCast<Decl>(*sym.node), *prev);
            break;
        }
    }
    ctx.AddDeclName(names, StaticCast<Decl>(*sym.node));
}

void TypeChecker::TypeCheckerImpl::CheckRedefinitionInDeclHelper(ASTContext& ctx, std::vector<Symbol*>& syms)
{
    auto ignoredMacroDecl = [](const Node& node) {
        return node.astKind == ASTKind::MACRO_EXPAND_DECL || node.TestAttr(Attribute::MACRO_INVOKE_FUNC);
    };
    for (auto sym : syms) {
        // macro expanded decls are not added into declMap.
        // macro invoke func can NOT be seen by developer so should not be added.
        if (ignoredMacroDecl(*sym->node)) {
            continue;
        }
        std::string scopeName = ScopeManagerApi::GetScopeNameWithoutTail(sym->scopeName);
        auto names = std::make_pair(sym->name, scopeName);
        if (ctx.curPackage->TestAttr(Attribute::TOOL_ADD)) {
            ctx.AddDeclName(names, StaticCast<Decl>(*sym->node));
            continue; // Ignore redefinition checking for cjogen package.
        }
        CollectDeclMapAndCheckRedefinitionForOneSymbol(ctx, *sym, names);
    }
}

void TypeChecker::TypeCheckerImpl::CheckConflictDeclWithSubPackage(const Package& pkg)
{
    if (pkg.files.empty()) {
        return;
    }
    std::unordered_set<std::string> subPkgNames;
    auto subDirs = FileUtil::GetDirectories(FileUtil::GetDirPath(pkg.files[0]->filePath));
    for (auto& it : subDirs) {
        subPkgNames.emplace(it.name);
    }
    std::vector<Ptr<Decl>> toplevelDecls;
    IterateToplevelDecls(pkg, [&toplevelDecls](auto& decl) {
        if (decl->TestAttr(Attribute::IS_BROKEN)) {
            return;
        }
        if (auto vpd = DynamicCast<VarWithPatternDecl*>(decl.get())) {
            for (auto it : FlattenVarWithPatternDecl(*vpd)) {
                if (auto vp = DynamicCast<VarPattern*>(it)) {
                    toplevelDecls.emplace_back(vp->varDecl.get());
                }
            }
        } else {
            toplevelDecls.emplace_back(decl.get());
        }
    });
    for (auto decl : toplevelDecls) {
        if (subPkgNames.count(decl->identifier) != 0) {
            auto fullSubName = pkg.fullPackageName + "." + decl->identifier;
            diag.DiagnoseRefactor(DiagKindRefactor::sema_conflict_with_sub_package, *decl,
                MakeRange(decl->identifier), decl->identifier.Val(), fullSubName);
        }
    }
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, Ptr<Node> type)
{
    if (type == nullptr) {
        return {TypeManager::GetInvalidTy()};
    }
    // If ty is not nullptr, it means this type's ty is already set, no matter whether this type is legal or not.
    if (!Ty::IsInitialTy(type->DataTy())) {
        return type->GetTy();
    }
    switch (type->astKind) {
        case ASTKind::PRIMITIVE_TYPE: {
            auto primitiveType = StaticAs<ASTKind::PRIMITIVE_TYPE>(type);
            primitiveType->SetTy(
                {TypeManager::GetPrimitiveTy(primitiveType->kind), primitiveType->modal.ToModalInfo()});
            return primitiveType->GetTy();
        }
        case ASTKind::REF_TYPE: {
            auto refType = StaticAs<ASTKind::REF_TYPE>(type);
            refType->SetTy(GetTyFromASTType(ctx, *refType));
            return refType->GetTy();
        }
        case ASTKind::QUALIFIED_TYPE: {
            auto qualifiedType = StaticAs<ASTKind::QUALIFIED_TYPE>(type);
            qualifiedType->SetTy(GetTyFromASTType(ctx, *qualifiedType));
            return qualifiedType->GetTy();
        }
        case ASTKind::VARRAY_TYPE: {
            auto varrayType = StaticAs<ASTKind::VARRAY_TYPE>(type);
            varrayType->SetTy(GetTyFromASTType(ctx, *varrayType));
            return varrayType->GetTy();
        }
        case ASTKind::TUPLE_TYPE: {
            auto tupleType = StaticAs<ASTKind::TUPLE_TYPE>(type);
            tupleType->SetTy(GetTyFromASTType(ctx, *tupleType));
            return tupleType->GetTy();
        }
        case ASTKind::PAREN_TYPE: {
            auto parenType = StaticAs<ASTKind::PAREN_TYPE>(type);
            auto innerTy = GetTyFromASTType(ctx, parenType->type.get());
            // Parsing rejects modes inside parentheses; only the parenthesized type can carry a mode.
            parenType->SetTy({innerTy.Ty(), parenType->modal.ToModalInfo()});
            return parenType->GetTy();
        }
        case ASTKind::FUNC_TYPE: {
            auto funcType = StaticAs<ASTKind::FUNC_TYPE>(type);
            funcType->SetTy(GetTyFromASTType(ctx, *funcType));
            return funcType->GetTy();
        }
        case ASTKind::OPTION_TYPE: {
            auto optionType = StaticAs<ASTKind::OPTION_TYPE>(type);
            optionType->SetTy(GetTyFromASTType(ctx, *optionType));
            return optionType->GetTy();
        }
        case ASTKind::INVALID_TYPE: {
            auto invalidType = StaticAs<ASTKind::INVALID_TYPE>(type);
            invalidType->SetTy(ModalTy{TypeManager::GetInvalidTy()});
            return invalidType->GetTy();
        }
        case ASTKind::THIS_TYPE:
            CJC_ABORT(); // ThisType should not enter current func.
            // Fall-through
        default: {
            return {TypeManager::GetInvalidTy()};
        }
    }
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, RefType& rt)
{
    // If rt.GetTy() is nullptr but rt.ref.target is packageDecl, rt is the base of another qualified type and is
    // already resolved.
    if ((rt.ref.target && rt.ref.target->astKind == ASTKind::PACKAGE_DECL) || !Ty::IsInitialTy(rt.DataTy())) {
        return rt.GetTy();
    }
    // Get scope target.
    auto targets = LookupTopLevel(ctx, rt.ref.identifier, rt.scopeName, rt);
    // A copy of scopeTargets for better error messages.
    // If non types are defined, error message will be 'xxx' is not a type
    // If cannot find any declarations, error message will be undeclared type name 'xxx'
    auto allTargets = std::vector<Ptr<Decl>>(targets);

    // Remove all non-type decls.
    Utils::EraseIf(targets, [](Ptr<const Decl> d) { return !d || !d->IsTypeDecl(); });

    std::sort(targets.begin(), targets.end(),
        [](Ptr<const Decl> d1, Ptr<const Decl> d2) {
            if (d1->scopeLevel > d2->scopeLevel) {
                return true;
            } else if (d1->scopeLevel == d2->scopeLevel) {
                // Ranking overloads also by specific > common
                if (d1->TestAttr(Attribute::SPECIFIC)) {
                    return true;
                }
            }
            return false;
        });

    Ptr<Decl> target{nullptr};
    if (targets.empty()) {
        if (!ctx.packageDecls.empty()) {
            // a.b.c, ref a not found, but packagedecl of [a a.b] may exist.
            return {TypeManager::GetInvalidTy()};
        }
        if (allTargets.empty()) {
            diag.Diagnose(rt, DiagKind::sema_undeclared_type_name, rt.ref.identifier.Val());
        } else {
            diag.Diagnose(rt, DiagKind::sema_not_a_type, rt.ref.identifier.Val());
        }
        return {TypeManager::GetInvalidTy()};
    }

    if (targets.size() == 1 ||
        // The other case must be scopeTargets.size() > 1, so no need to check
        // this condition. scopeTargets is sorted, so only need to check whether
        // scope levels are equal or not. If they are equal then rt is ambiguous.
        (targets[0]->scopeLevel > targets[1]->scopeLevel) ||
        // With equal scope levels specific declaration are prefered over the common ones
        (targets[0]->TestAttr(Attribute::SPECIFIC))) {
        target = targets[0];
        if (auto builtin = DynamicCast<BuiltInDecl>(target); builtin && builtin->type == BuiltInType::CFUNC) {
            auto ty = GetTyFromASTCFuncType(ctx, rt);
            rt.ref.target = target;
            return ty;
        }
        ReplaceTarget(&rt, target);
        // Get semaTy only by name, no need to check inside.
        auto typeArgs = GetModalTysFromASTType(ctx, rt.typeArguments);
        rt.SetTy(GetTyFromASTType(*target, typeArgs, rt.modal.ToModalInfo()));
        return rt.GetTy();
    }
    // If there are more than one targets and the scope are the same then report ambiguous error.
    DiagAmbiguousUse(diag, rt, rt.ref.identifier, targets, importManager);
    return {TypeManager::GetInvalidTy()};
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTCFuncType(ASTContext& ctx, const Type& type)
{
    auto typeArgs = type.GetTypeArgs();
    if (typeArgs.size() != 1) {
        diag.DiagnoseRefactor(
            DiagKindRefactor::sema_generic_argument_no_match, type, MakeRange(type.GetBegin(), type.GetEnd()));
        return {TypeManager::GetInvalidTy()};
    }
    return ResolveCFuncSignature(ctx, *typeArgs[0]).With(type.modal.ToModalInfo());
}

ModalTy TypeChecker::TypeCheckerImpl::ResolveCFuncAliases(ASTContext& ctx, ModalTy ty)
{
    // Resolve the alias body before substituting arguments. This allows Id<Id<Signature>>
    // while still detecting cycles in forward references before the alias substitution pass.
    while (auto alias = DynamicCast<TypeAliasTy>(ty.Ty())) {
        auto decl = alias->declPtr;
        if (!decl || !decl->type || decl->checkFlag == InheritanceVisitStatus::VISITING ||
            decl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
            return {TypeManager::GetInvalidTy()};
        }
        auto previous = decl->checkFlag;
        decl->checkFlag = InheritanceVisitStatus::VISITING;
        if (Ty::IsInitialTy(decl->DataTy())) {
            SetDeclTy(*decl);
        }
        auto body = ResolveCFuncAliases(ctx, GetTyFromASTType(ctx, decl->type.get()));
        decl->checkFlag = previous;
        ty = typeManager.GetInstantiatedTy(body, GenerateTypeMapping(*decl, alias->TyArgs()));
    }
    return ty;
}

ModalTy TypeChecker::TypeCheckerImpl::ResolveCFuncSignature(ASTContext& ctx, Type& signature)
{
    auto ty = ResolveCFuncAliases(ctx, GetTyFromASTType(ctx, &signature));
    auto func = DynamicCast<FuncTy>(ty.Ty());
    if (!func || func->isC) {
        diag.Diagnose(signature.GetBegin(), signature.GetEnd(), DiagKind::sema_cfunc_type);
        return {TypeManager::GetInvalidTy()};
    }
    return {typeManager.GetFunctionTy(func->paramTys, func->retTy, {.isC = true})};
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, QualifiedType& qt)
{
    // If qt.GetTy() is nullptr but qt.target is packageDecl, qt is the base of another qualified type and is already
    // resolved.
    bool earlyQuit = (qt.target && qt.target->astKind == ASTKind::PACKAGE_DECL) || !Ty::IsInitialTy(qt.DataTy());
    if (earlyQuit) {
        return qt.GetTy();
    }
    Ptr<Type> baseType = qt.baseType.get();
    CJC_ASSERT(baseType != nullptr);
    if (baseType->astKind == ASTKind::INVALID_TYPE) {
        return {TypeManager::GetInvalidTy()};
    }
    std::string packageName = ASTContext::GetPackageName(baseType);
    auto [packageDecl, isConflicted] = importManager.GetImportedPackageDecl(&qt, packageName);
    if (isConflicted) {
        diag.Diagnose(qt, DiagKind::sema_package_name_conflict, packageName);
        return {TypeManager::GetInvalidTy()};
    } else if (packageDecl) {
        ReplaceTarget(baseType, packageDecl);
        // Base node of current package qualifier node is useless.
        // So set all parent nodes as type of invalid to avoid checking their types.
        auto curType = &qt;
        do {
            CJC_NULLPTR_CHECK(curType->baseType);
            curType->baseType->SetTy({TypeManager::GetInvalidTy()});
            curType = DynamicCast<QualifiedType*>(curType->baseType.get());
        } while (curType != nullptr);
    } else {
        baseType->SetTy(GetTyFromASTType(ctx, baseType));
    }
    Ptr<Decl> targetOfBaseType = baseType->GetTarget();
    // Check targetOfBaseType.
    std::vector<Ptr<Decl>> targetsOfField;
    if (targetOfBaseType != nullptr) {
        targetsOfField = FieldLookup(ctx, targetOfBaseType, qt.field, LookupInfo{{}, nullptr, false, false, false});
    }
    if (targetsOfField.empty()) {
        diag.Diagnose(qt, qt.field.Begin(), DiagKind::sema_undeclared_type_name, qt.field.Val());
        return {TypeManager::GetInvalidTy()};
    }
    auto target = targetsOfField.front();
    CJC_NULLPTR_CHECK(target);
    if (!target->IsTypeDecl()) {
        diag.Diagnose(qt, qt.field.Begin(), DiagKind::sema_not_a_type, qt.field.Val());
        return {TypeManager::GetInvalidTy()};
    }
    // Bind target-user relationship.
    ReplaceTarget(&qt, target);
    if (auto builtin = DynamicCast<BuiltInDecl>(target); builtin && builtin->type == BuiltInType::CFUNC) {
        qt.SetTy(GetTyFromASTCFuncType(ctx, qt));
        return qt.GetTy();
    }
    // Get semaTy only by name, no need to check inside.
    auto typeArgs = GetModalTysFromASTType(ctx, qt.typeArguments);
    qt.SetTy(GetTyFromASTType(*target, typeArgs, qt.modal.ToModalInfo()));
    return qt.GetTy();
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, VArrayType& varrayType)
{
    varrayType.typeArgument->SetTy(GetTyFromASTType(ctx, varrayType.typeArgument.get()));
    auto expr = StaticAs<ASTKind::CONSTANT_TYPE>(varrayType.constantType.get())->constantExpr.get();
    CJC_ASSERT(expr && expr->astKind == ASTKind::LIT_CONST_EXPR);
    auto le = StaticAs<ASTKind::LIT_CONST_EXPR>(expr);
#if CANGJIE_CODEGEN_CJNATIVE_BACKEND
    auto lengthLimitKind = TypeKind::TYPE_INT64;
#endif
    le->constNumValue.asInt.InitIntLiteral(le->stringValue, lengthLimitKind);
    le->constNumValue.asInt.SetOutOfRange(Cangjie::TypeManager::GetPrimitiveTy(lengthLimitKind));
    if (le->constNumValue.asInt.IsOutOfRange()) {
        (void)diag.DiagnoseRefactor(DiagKindRefactor::sema_exceed_num_value_range, *le, le->stringValue,
#if CANGJIE_CODEGEN_CJNATIVE_BACKEND
            "Int64");
#endif
        return {TypeManager::GetInvalidTy()};
    }
    varrayType.SetTy({typeManager.GetVArrayTy(*varrayType.typeArgument->GetTy(), le->constNumValue.asInt.Int64()),
        varrayType.modal.ToModalInfo()});
    return varrayType.GetTy();
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, TupleType& tupleType)
{
    if (!Ty::IsInitialTy(tupleType.DataTy())) {
        return tupleType.GetTy();
    }
    std::vector<DataTy> elemTy;
    for (auto& fieldType : tupleType.fieldTypes) {
        if (!fieldType) {
            return {TypeManager::GetInvalidTy()};
        }
        fieldType->SetTy(GetTyFromASTType(ctx, fieldType.get()));
        if (Ty::IsInitialTy(fieldType->DataTy())) {
            return {TypeManager::GetInvalidTy()};
        }
        elemTy.push_back(fieldType->DataTy());
    }
    tupleType.SetTy({typeManager.GetTupleTy(elemTy), tupleType.modal.ToModalInfo()});
    return tupleType.GetTy();
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, FuncType& funcType)
{
    if (!Ty::IsInitialTy(funcType.DataTy())) {
        return funcType.GetTy();
    }
    std::vector<ModalTy> paramTys;
    for (auto& paramType : funcType.paramTypes) {
        if (!paramType) {
            return {TypeManager::GetInvalidTy()};
        }
        paramType->SetTy(GetTyFromASTType(ctx, paramType.get()));
        if (Ty::IsInitialTy(paramType->DataTy())) {
            return {TypeManager::GetInvalidTy()};
        }
        paramTys.push_back(paramType->GetTy());
    }
    if (!funcType.retType) {
        return {TypeManager::GetInvalidTy()};
    }
    funcType.retType->SetTy(GetTyFromASTType(ctx, funcType.retType.get()));
    if (!funcType.retType->GetTy()) {
        return {TypeManager::GetInvalidTy()};
    }
    funcType.SetTy(
        {typeManager.GetFunctionTy(paramTys, funcType.retType->GetTy(), {funcType.isC}), funcType.modal.ToModalInfo()});
    return funcType.GetTy();
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(ASTContext& ctx, OptionType& optionType)
{
    if (optionType.componentType) {
        optionType.componentType->SetTy(GetTyFromASTType(ctx, optionType.componentType.get()));
    }
    if (optionType.desugarType) {
        optionType.SetTy(GetTyFromASTType(ctx, *optionType.desugarType));
    } else {
        optionType.SetTy({TypeManager::GetInvalidTy()});
    }
    return optionType.GetTy();
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromASTType(
    Decl& decl, const std::vector<ModalTy>& typeArgs, ModalInfo modal)
{
    if (decl.astKind == ASTKind::BUILTIN_DECL) {
        auto bid = StaticAs<ASTKind::BUILTIN_DECL>(&decl);
        return GetTyFromBuiltinDecl(*bid, typeArgs, modal);
    }
    std::vector<DataTy> dataTypeArgs;
    dataTypeArgs.reserve(typeArgs.size());
    for (const auto& m : typeArgs) {
        dataTypeArgs.push_back(m.Ty());
    }
    switch (decl.astKind) {
        case ASTKind::CLASS_DECL: {
            auto cd = StaticAs<ASTKind::CLASS_DECL>(&decl);
            return {typeManager.GetClassTy(*cd, dataTypeArgs), modal};
        }
        case ASTKind::INTERFACE_DECL: {
            auto id = StaticAs<ASTKind::INTERFACE_DECL>(&decl);
            return {typeManager.GetInterfaceTy(*id, dataTypeArgs), modal};
        }
        case ASTKind::STRUCT_DECL: {
            auto sd = StaticAs<ASTKind::STRUCT_DECL>(&decl);
            return {typeManager.GetStructTy(*sd, dataTypeArgs), modal};
        }
        case ASTKind::ENUM_DECL: {
            auto ed = StaticAs<ASTKind::ENUM_DECL>(&decl);
            return {typeManager.GetEnumTy(*ed, dataTypeArgs), modal};
        }
        case ASTKind::TYPE_ALIAS_DECL: {
            auto tad = StaticAs<ASTKind::TYPE_ALIAS_DECL>(&decl);
            return {typeManager.GetTypeAliasTy(*tad, dataTypeArgs), modal};
        }
        case ASTKind::GENERIC_PARAM_DECL: {
            auto gpd = StaticAs<ASTKind::GENERIC_PARAM_DECL>(&decl);
            return {typeManager.GetGenericsTy(*gpd), modal};
        }
        default:
            return decl.GetTy();
    }
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromBuiltinDecl(
    const BuiltInDecl& bid, const std::vector<DataTy>& typeArgs, ModalInfo modal)
{
    switch (bid.type) {
        case BuiltInType::ARRAY:
            return GetBuiltInArrayType(typeArgs, modal);
        case BuiltInType::POINTER:
            return GetBuiltInPointerType(typeArgs, modal);
        case BuiltInType::CSTRING:
            return {TypeManager::GetCStringTy(), modal};
        case BuiltInType::VARRAY:
            return GetBuiltInVArrayType(typeArgs, modal);
        case BuiltInType::CFUNC:
            CJC_ASSERT(false && "GetTyFromBuiltinDecl(DataTy): CFUNC requires ModalTy type arguments");
            return {TypeManager::GetInvalidTy()};
        default:
            return {TypeManager::GetInvalidTy()};
    }
}

ModalTy TypeChecker::TypeCheckerImpl::GetTyFromBuiltinDecl(
    const BuiltInDecl& bid, const std::vector<ModalTy>& typeArgs, ModalInfo modal)
{
    if (bid.type == BuiltInType::CFUNC) {
        return GetBuiltinCFuncType(typeArgs, modal);
    }
    std::vector<DataTy> dataArgs;
    dataArgs.reserve(typeArgs.size());
    for (const auto& m : typeArgs) {
        dataArgs.push_back(m.Ty());
    }
    return GetTyFromBuiltinDecl(bid, dataArgs, modal);
}

ModalTy TypeChecker::TypeCheckerImpl::GetBuiltInPointerType(const std::vector<DataTy>& typeArgs, ModalInfo modal)
{
    DataTy elemD = typeArgs.empty() ? TypeManager::GetInvalidTy() : typeArgs[0];
    return {typeManager.GetPointerTy(elemD), modal};
}

ModalTy TypeChecker::TypeCheckerImpl::GetBuiltInArrayType(const std::vector<DataTy>& typeArgs, ModalInfo modal)
{
    if (typeArgs.size() > 1) {
        return {TypeManager::GetInvalidTy()};
    }
    DataTy elemD = typeArgs.empty() ? TypeManager::GetInvalidTy() : typeArgs[0];
    return {typeManager.GetArrayTy(elemD, 1), modal};
}

ModalTy TypeChecker::TypeCheckerImpl::GetBuiltInVArrayType(const std::vector<DataTy>& typeArgs, ModalInfo modal)
{
    CJC_ASSERT(typeArgs.size() == 1);
    DataTy elemD = typeArgs.empty() ? TypeManager::GetInvalidTy() : typeArgs[0];
    return {typeManager.GetVArrayTy(*elemD, 0), modal};
}

AST::ModalTy TypeChecker::TypeCheckerImpl::GetBuiltinCFuncType(
    const std::vector<AST::ModalTy>& typeArgs, ModalInfo modal)
{
    // the return type is CFunc<T>
    CJC_ASSERT(typeArgs.size() == 1 && typeArgs[0].IsCorrect());
    return {typeManager.GetFunctionTy(typeArgs, typeArgs[0], {.isC = true}), modal};
}

std::vector<DataTy> TypeChecker::TypeCheckerImpl::GetTyFromASTType(
    const std::vector<OwnedPtr<GenericParamDecl>>& typeParameters)
{
    std::vector<DataTy> typeArgs;
    for (auto& gpd : typeParameters) {
        if (Ty::IsInitialTy(gpd->DataTy())) {
            gpd->SetTy(GetTyFromASTType(*gpd, {}, {}));
        }
        typeArgs.push_back(gpd->DataTy());
    }
    return typeArgs;
}

std::vector<ModalTy> TypeChecker::TypeCheckerImpl::GetModalTysFromASTType(
    ASTContext& ctx, std::vector<OwnedPtr<Type>>& typeArguments)
{
    std::vector<ModalTy> typeArgs;
    typeArgs.reserve(typeArguments.size());
    for (auto& arg : typeArguments) {
        if (Ty::IsInitialTy(arg->DataTy())) {
            auto ty = GetTyFromASTType(ctx, arg.get());
            arg->SetTy({ty.Ty()});
            CJC_ASSERT(arg->TestAttr(Attribute::IS_BROKEN) || arg->GetTy().IsDataType());
        }
        typeArgs.push_back(arg->GetTy());
    }
    return typeArgs;
}

std::vector<DataTy> TypeChecker::TypeCheckerImpl::GetTyFromASTType(
    ASTContext& ctx, std::vector<OwnedPtr<Type>>& typeArguments)
{
    auto modalTys = GetModalTysFromASTType(ctx, typeArguments);
    std::vector<DataTy> typeArgs;
    typeArgs.reserve(modalTys.size());
    for (const auto& m : modalTys) {
        typeArgs.push_back(m.Ty());
    }
    return typeArgs;
}

void TypeChecker::TypeCheckerImpl::SetDeclTy(Decl& decl)
{
    std::vector<ModalTy> typeArgs;
    auto generic = decl.GetGeneric();
    if (generic) {
        for (DataTy dt : GetTyFromASTType(generic->typeParameters)) {
            typeArgs.emplace_back(dt);
        }
    }
    decl.SetTy(GetTyFromASTType(decl, typeArgs, {}));
}

void TypeChecker::TypeCheckerImpl::SetTypeAliasDeclTy(ASTContext& ctx, TypeAliasDecl& tad)
{
    SetDeclTy(tad);
    if (tad.type == nullptr) {
        return;
    }
    tad.type->SetTy(GetTyFromASTType(ctx, tad.type.get()));
    if (!tad.type->GetTy().IsCorrect()) {
        std::string name;
        if (auto rt = DynamicCast<RefType*>(tad.type.get()); rt) {
            name = rt->ref.identifier;
        } else if (auto qt = DynamicCast<QualifiedType*>(tad.type.get()); qt) {
            name = qt->field;
        } else {
            name = "Unknown type";
        }
        diag.Diagnose(*tad.type, DiagKind::sema_not_a_type, name);
    }
}

void TypeChecker::TypeCheckerImpl::ResolveOneDecl(ASTContext& ctx, Decl& decl)
{
    switch (decl.astKind) {
        case ASTKind::CLASS_DECL:
            if (decl.HasAnno(AnnotationKind::ANNOTATION)) {
                decl.EnableAttr(Attribute::IS_ANNOTATION);
            }
            [[fallthrough]];
        case ASTKind::STRUCT_DECL:
        case ASTKind::INTERFACE_DECL:
        case ASTKind::ENUM_DECL: {
            auto id = RawStaticCast<InheritableDecl*>(&decl);
            SetDeclTy(*id);
            if (decl.TestAttr(Attribute::C) && !id->inheritedTypes.empty()) {
                diag.Diagnose(decl, DiagKind::sema_c_type_cannot_implement_interface, decl.identifier.Val());
            }
            for (auto& superType : id->inheritedTypes) {
                superType->SetTy(GetTyFromASTType(ctx, superType.get()));
            }
            break;
        }
        case ASTKind::FUNC_DECL:
        case ASTKind::GENERIC_PARAM_DECL:
        case ASTKind::EXTEND_DECL:
            SetDeclTy(decl);
            break;
        case ASTKind::BUILTIN_DECL:
            // BuiltInDecl ty is set in CreateBuiltinDecls; member FuncDecl tys are set in ResolveBuiltinDeclMembers.
            break;
        case ASTKind::VAR_WITH_PATTERN_DECL: {
            auto& vpd = StaticCast<VarWithPatternDecl&>(decl);
            Walker(vpd.irrefutablePattern.get(), [&ctx, &vpd](auto node) {
                if (auto vd = DynamicCast<VarDecl*>(node)) {
                    // Collect mapping from VarDecl to the outer VarWithPatternDecl.
                    ctx.StoreOuterVarWithPatternDecl(*vd, vpd);
                }
                return VisitAction::WALK_CHILDREN;
            }).Walk();
            break;
        }
        default:
            break;
    }
}

void TypeChecker::TypeCheckerImpl::ResolveBuiltinDeclMembers(const std::vector<AST::Symbol*>& syms)
{
    for (auto sym : syms) {
        if (sym->node->begin.fileID > 1) {
            break;
        }
        auto bd = DynamicCast<BuiltInDecl>(sym->node);
        if (!bd) {
            continue;
        }
        CJC_ASSERT(bd->GetTy().IsCorrect());
        for (auto& member : bd->GetMemberDecls()) {
            auto fd = StaticCast<FuncDecl>(member.get());
            if (fd->generic) {
                GetTyFromASTType(fd->generic->typeParameters);
            }
            auto paramTys = GetFuncBodyParamTys(*fd->funcBody);
            // cannot assert paramTy's are valid, because core package may be broken itself
            if (!fd->TestAttr(Attribute::CONSTRUCTOR)) {
                continue;
            }
            ModalTy retTy = fd->TestAttr(Attribute::STATIC)
                ? ModalTy{TypeManager::GetPrimitiveTy(TypeKind::TYPE_UNIT)}
                : bd->GetTy();
            if (!fd->funcBody->paramLists.empty() && fd->funcBody->paramLists[0]->thisParam &&
                fd->funcBody->paramLists[0]->thisParam->GetTy().IsCorrect()) {
                retTy = fd->funcBody->paramLists[0]->thisParam->GetTy();
            } else if (!fd->funcBody->paramLists.empty() && fd->funcBody->paramLists[0]->thisParam) {
                retTy = retTy.With(fd->funcBody->paramLists[0]->thisParam->modal.ToModalInfo());
            }
            fd->SetTy({typeManager.GetFunctionTy(paramTys, retTy)});
            fd->funcBody->SetTy(fd->GetTy());
            if (fd->funcBody->retType) {
                fd->funcBody->retType->SetTy(retTy);
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::ResolveDecls(ASTContext& ctx)
{
    std::vector<Symbol*> syms = SearchSymbol::GetAllDecls(ctx);
    for (auto& sym : syms) {
        if (sym->node->astKind == ASTKind::VAR_DECL || sym->node->astKind == ASTKind::FUNC_DECL) {
            SetOuterFunctionDecl(*StaticCast<Decl*>(sym->node));
        }
    }
    for (auto& sym : syms) {
        if (auto decl = AST::As<ASTKind::DECL>(sym->node); decl) {
            ResolveOneDecl(ctx, *decl);
        }
    }
    ResolveBuiltinDeclMembers(syms);
}

void TypeChecker::TypeCheckerImpl::ResolveTypeAlias(const std::vector<Ptr<ASTContext>>& contexts)
{
    Utils::ProfileRecorder recorder("PreCheck", "ResolveTypeAlias");
    auto setTypAliasFunc = [this](ASTContext& ctx, TypeAliasDecl& tad) { return SetTypeAliasDeclTy(ctx, tad); };
    auto substituteFunc = [this](ASTContext&, TypeAliasDecl& tad) { return SubstituteTypeAliasForAlias(tad); };
    // Resolve all targets for typeAlias decls.
    for (auto ctx : contexts) {
        IterateToplevelDecls(*ctx->curPackage, [&ctx, &setTypAliasFunc](const OwnedPtr<Decl>& decl) {
            if (decl->astKind == ASTKind::TYPE_ALIAS_DECL) {
                setTypAliasFunc(*ctx, *StaticAs<ASTKind::TYPE_ALIAS_DECL>(decl.get()));
            }
        });
    }
    for (auto ctx : contexts) {
        // TypeAlias circle check before substitution.
        TypeAliasCircleCheck(*ctx);
        // Substitute typealiased decl types.
        IterateToplevelDecls(*ctx->curPackage, [&ctx, &substituteFunc](const OwnedPtr<Decl>& decl) {
            if (decl->astKind == ASTKind::TYPE_ALIAS_DECL) {
                substituteFunc(*ctx, *StaticAs<ASTKind::TYPE_ALIAS_DECL>(decl.get()));
            }
        });
    }
}

void TypeChecker::TypeCheckerImpl::SetTypeTy(ASTContext& ctx, Type& type)
{
    type.SetTy(GetTyFromASTType(ctx, &type));
    // Set aliasTy for a type reference if refer a type alias. Use to export alias info when export cjo.
    if (auto target = type.GetTarget(); target && target->TyKind() == TypeKind::TYPE) {
        std::vector<ModalTy> typeArgs;
        for (auto typeArg : type.GetTypeArgs()) {
            typeArgs.emplace_back(typeArg->GetTy());
        }
        std::vector<DataTy> dataTypeArgsForMapping;
        dataTypeArgsForMapping.reserve(typeArgs.size());
        for (const auto& m : typeArgs) {
            dataTypeArgsForMapping.push_back(m.Ty());
        }
        TypeSubst typeMapping = GenerateTypeMapping(*target, dataTypeArgsForMapping);
        auto instAliasedTy = typeManager.GetInstantiatedTy(target->GetTy(), typeMapping);
        type.aliasTy = instAliasedTy.Ty();
    }
    type.SetTy(typeManager.SubstituteTypeAliasInTy(type.GetTy()));
    type.SetTy(type.GetTy().With(type.modal.ToModalInfo()));
}

void TypeChecker::TypeCheckerImpl::SubstituteTypeAliasForAlias(TypeAliasDecl& tad)
{
    auto resolveTypes = [this](Ptr<Node> node) -> VisitAction {
        switch (node->astKind) {
            case ASTKind::PRIMARY_CTOR_DECL:
                return VisitAction::SKIP_CHILDREN;
            case ASTKind::PRIMITIVE_TYPE:
            case ASTKind::REF_TYPE:
            case ASTKind::QUALIFIED_TYPE:
            case ASTKind::TUPLE_TYPE:
            case ASTKind::PAREN_TYPE:
            case ASTKind::FUNC_TYPE:
            case ASTKind::OPTION_TYPE: {
                auto type = StaticAs<ASTKind::TYPE>(node);
                CJC_ASSERT(type->GetTy());
                type->SetTy(typeManager.SubstituteTypeAliasInTy(type->GetTy()));
                return VisitAction::WALK_CHILDREN;
            }
            default:
                break;
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(&tad, resolveTypes).Walk();
}

void TypeChecker::TypeCheckerImpl::ResolveNames(ASTContext& ctx)
{
    auto id = Walker::GetNextWalkerID();
    // NOTE: ThisType should be resolved with function and it's parent.
    auto resolveSingleType = [&ctx, id, this](Ptr<Node> node) -> VisitAction {
        // A type alias is only legal at top level. The parser reports one in any other scope and marks it
        // IS_BROKEN, but keeps the declaration in the tree. Resolving its RHS can bind the alias to its own
        // alias type (e.g. 'class C { type E = C.E }'), and alias substitution then recurses until the stack
        // overflows: only top-level aliases go through ResolveTypeAlias, which resolves their RHS before the
        // cycle check marks self-referential ones. TypeCheck skips broken decls anyway.
        if (node->astKind == ASTKind::TYPE_ALIAS_DECL && node->TestAttr(Attribute::IS_BROKEN)) {
            return VisitAction::SKIP_CHILDREN;
        }
        switch (node->astKind) {
            case ASTKind::REF_TYPE:
            case ASTKind::PRIMITIVE_TYPE:
            case ASTKind::QUALIFIED_TYPE:
            case ASTKind::VARRAY_TYPE:
            case ASTKind::TUPLE_TYPE:
            case ASTKind::PAREN_TYPE:
            case ASTKind::FUNC_TYPE:
            case ASTKind::OPTION_TYPE: {
                auto type = StaticAs<ASTKind::TYPE>(node);
                SetTypeTy(ctx, *type);
                if (auto qt = DynamicCast<QualifiedType*>(node); qt && qt->TestAttr(Attribute::IS_CHECK_VISITED)) {
                    // Update id to ignore baseType for unchanged type in incremental compilation.
                    CJC_NULLPTR_CHECK(qt->baseType);
                    qt->baseType->visitedByWalkerID = id;
                }
                return VisitAction::WALK_CHILDREN;
            }
            default:
                break;
        }
        return VisitAction::WALK_CHILDREN;
    };
    std::vector<Symbol*> syms = SearchSymbol::GetToplevelDecls(ctx);
    for (auto sym : syms) {
        CJC_NULLPTR_CHECK(sym);
        Walker(sym->node, id, resolveSingleType).Walk();
    }
    if (ci->invocation.globalOptions.enableMacroInLSP) {
        for (auto& file : ctx.curPackage->files) {
            for (auto& it : file->originalMacroCallNodes) {
                Walker(it.get(), id, resolveSingleType).Walk();
            }
        }
    }
}

bool TypeChecker::TypeCheckerImpl::CheckAndReduceUpperBounds(GenericsTy& genericTy, const std::set<DataTy>& upperBounds)
{
    if (!Ty::AreTysCorrect(upperBounds)) {
        return false;
    }
    if (upperBounds.size() <= 1) {
        return true;
    }
    std::set<ModalTy> modalUpperBounds;
    for (auto ub : upperBounds) {
        modalUpperBounds.emplace(ModalTy{ub});
    }
    auto joinAndMeet = JoinAndMeet(typeManager, modalUpperBounds);
    auto meetRes = joinAndMeet.MeetAsVisibleTy();
    if (std::get_if<ModalTy>(&meetRes)) {
        auto maxCommonChildTy = std::get<ModalTy>(meetRes).Ty();
        for (const auto& it : upperBounds) {
            if (it != maxCommonChildTy) {
                genericTy.upperBounds.erase(it);
            }
        }
        return true;
    } else {
        genericTy.isUpperBoundLegal = false;
        genericTy.upperBounds.clear();
        return false;
    }
}

bool TypeChecker::TypeCheckerImpl::ValidRecursiveConstraintCheck(const Generic& generic)
{
    for (auto& it : generic.typeParameters) {
        CJC_NULLPTR_CHECK(it);
        auto genericTy = StaticCast<GenericsTy*>(it->DataTy());
        if (!genericTy) {
            continue;
        }
        for (auto& upper : genericTy->upperBounds) {
            CJC_NULLPTR_CHECK(upper);
            if (upper->IsGeneric() && AreUpperBoundsDirectlyRecursive({}, upper)) {
                auto upperGenericTy = StaticCast<GenericsTy*>(upper);
                CJC_NULLPTR_CHECK(upperGenericTy);
                upperGenericTy->isUpperBoundLegal = false;
                CJC_NULLPTR_CHECK(genericTy->decl);
                diag.DiagnoseRefactor(DiagKindRefactor::sema_generic_param_directly_recursive, *genericTy->decl,
                    genericTy->decl->identifier, upperGenericTy->String());
                return false;
            }
            if (!upper->IsClassLike() && IsGenericParamExistInUpperBounds(*genericTy, upper)) {
                genericTy->isUpperBoundLegal = false;
                CJC_NULLPTR_CHECK(genericTy->decl);
                diag.DiagnoseRefactor(
                    DiagKindRefactor::sema_generic_param_exist_in_class_irrelevant_upperbound_recursively,
                    *genericTy->decl, genericTy->decl->identifier, upper->String());
                return false;
            }
        }
    }
    return true;
}

bool TypeChecker::TypeCheckerImpl::CheckUpperBoundsLegality(const Generic& generic)
{
    for (auto& gp : generic.typeParameters) {
        CJC_NULLPTR_CHECK(gp);
        auto genericsTy = StaticCast<GenericsTy*>(gp->DataTy());
        if (!genericsTy) {
            return false;
        }
        for (auto& upper : genericsTy->upperBounds) {
            CJC_NULLPTR_CHECK(upper);
            if (!CheckUpperBoundsLegalityRecursively(upper)) {
                return false;
            }
        }
    }
    return true;
}

bool TypeChecker::TypeCheckerImpl::CheckUpperBoundsLegalityRecursively(DataTy upper)
{
    auto decl = Ty::GetDeclPtrOfTy(upper);
    if (!decl) {
        return true; // If upper is not user defined type decl, just treat current checking as passed.
    }
    const auto& typeArgs = Is<FuncTy>(upper) ? upper->TyArgs() : std::vector<DataTy>{};
    if (!typeManager.CheckGenericDeclInstantiation(decl, typeArgs)) {
        return false;
    }
    for (const auto& it : typeArgs) {
        if (!CheckUpperBoundsLegalityRecursively(it)) {
            return false;
        }
    }
    return true;
}

void TypeChecker::TypeCheckerImpl::SanityCheckForClassUpperBounds(
    GenericsTy& genericTy, const std::set<DataTy>& classUpperBounds)
{
    if (!CheckAndReduceUpperBounds(genericTy, classUpperBounds)) {
        auto diagInfo = Ty::GetTypesToStableStr(classUpperBounds, ", ");
        CJC_NULLPTR_CHECK(genericTy.decl);
        diag.DiagnoseRefactor(
            DiagKindRefactor::sema_multiple_class_upperbounds, *genericTy.decl, genericTy.decl->identifier, diagInfo);
        // NOTE: Use 'IN_REFERENCE_CYCLE' attribute to mark invalid upperbounds for genericParamDecl.
        genericTy.decl->EnableAttr(Attribute::IN_REFERENCE_CYCLE);
    }
}

void TypeChecker::TypeCheckerImpl::SanityCheckForOneGenericTy(GenericsTy& genericTy)
{
    std::set<DataTy> classUpperBounds;
    bool invalidUpperbound = false;
    std::set<DataTy, CmpTyByName> sortedUpperTys;
    sortedUpperTys.insert(genericTy.upperBounds.begin(), genericTy.upperBounds.end());
    for (auto& upper : sortedUpperTys) {
        CJC_NULLPTR_CHECK(upper);
        if (upper->IsAny() || upper->IsCType()) {
            continue; // Ignore for top type and ctype constraint.
        }
        if (upper->kind == TypeKind::TYPE_CLASS) {
            classUpperBounds.emplace(upper);
        } else if (upper->kind != TypeKind::TYPE_INTERFACE) {
            // Rule 1: There can only be interface or class bounds.
            diag.DiagnoseRefactor(DiagKindRefactor::sema_upper_bound_must_be_class_or_interface, *genericTy.decl,
                upper->String(), genericTy.String());
            invalidUpperbound = true;
            continue;
        }
    }
    if (invalidUpperbound) {
        return;
    }
    // Rule 2: If there are multiple classes, they must be in one inheritance chain.
    SanityCheckForClassUpperBounds(genericTy, classUpperBounds);
}

void TypeChecker::TypeCheckerImpl::AssumptionSanityCheck(const Generic& generic)
{
    // Rule 1: There can be no recursive constraint if the upper bound of a type argument is a class irrelevant type.
    if (!ValidRecursiveConstraintCheck(generic)) {
        return;
    }
    // Do sanity check recursively according to rule 2-5.
    for (auto& it : generic.typeParameters) {
        auto genericTy = StaticCast<GenericsTy*>(it->DataTy());
        if (!genericTy) {
            continue;
        }
        SanityCheckForOneGenericTy(*genericTy);
    }
}

void TypeChecker::TypeCheckerImpl::RegisterDirectSubtypes(ASTContext& ctx)
{
    for (auto sym : SearchSymbol::GetAllDecls(ctx)) {
        auto id = DynamicCast<InheritableDecl>(sym->node);
        if (id == nullptr || !Ty::IsTyCorrect(id->GetTy())) {
            continue;
        }
        for (auto& superType : id->inheritedTypes) {
            if (auto clt = DynamicCast<ClassLikeTy>(superType->DataTy()); clt) {
                clt->directSubtypes.emplace(id->DataTy());
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::CollectAssumption(ASTContext& ctx, const Decl& decl)
{
    switch (decl.astKind) {
        case ASTKind::FUNC_DECL:
        case ASTKind::BUILTIN_DECL:
        case ASTKind::CLASS_DECL:
        case ASTKind::INTERFACE_DECL:
        case ASTKind::STRUCT_DECL:
        case ASTKind::ENUM_DECL:
        case ASTKind::EXTEND_DECL: {
            auto generic = decl.GetGeneric();
            if (generic != nullptr) {
                Assumption(generic->assumptionCollection, ctx.gcBlames, decl);
            }
            break;
        }
        default:
            break;
    }
}

void TypeChecker::TypeCheckerImpl::ExposeGenericUpperBounds(ASTContext& ctx, const Generic& generic) const
{
    for (auto& it : generic.typeParameters) {
        CJC_NULLPTR_CHECK(it);
        auto genericTy = StaticCast<GenericsTy*>(it->DataTy());
        if (!genericTy) {
            continue;
        }
        std::set<DataTy> exposedUpperBounds(genericTy->upperBounds.begin(), genericTy->upperBounds.end());
        std::queue<Ptr<GenericsTy>> q;
        q.push(genericTy);
        std::unordered_set<Ptr<GenericsTy>> visited = {};
        while (!q.empty()) {
            auto gTy = q.front();
            q.pop();
            if (auto [_, success] = visited.emplace(gTy); !success) {
                continue;
            }
            for (auto upper : gTy->upperBounds) {
                if (upper->IsGeneric()) {
                    q.push(RawStaticCast<GenericsTy*>(upper));
                } else {
                    (void)exposedUpperBounds.emplace(upper);
                    auto& srcBlames = ctx.gcBlames[ModalTy{gTy}][ModalTy{upper}];
                    ctx.gcBlames[ModalTy{genericTy}][ModalTy{upper}].insert(srcBlames.begin(), srcBlames.end());
                }
            }
        }
        exposedUpperBounds.erase(genericTy); // Erase itself to avoid invalid looping.
        genericTy->upperBounds = std::move(exposedUpperBounds);
    }
}

void TypeChecker::TypeCheckerImpl::CheckAssumption(ASTContext& ctx, const Decl& decl)
{
    if (decl.TestAttr(Attribute::FROM_COMMON_PART)) {
        return;
    }

    auto generic = decl.GetGeneric();
    if (generic == nullptr) {
        return;
    }
    if (decl.TestAttr(Attribute::TOOL_ADD)) {
        ExposeGenericUpperBounds(ctx, *generic);
        return;
    }
    CheckGenericConstraints(ctx, *generic);
    if (!CheckUpperBoundsLegality(*generic)) {
        diag.Diagnose(decl, DiagKind::sema_generic_type_argument_not_match_constraint, decl.GetTy().String());
    }
    ExposeGenericUpperBounds(ctx, *generic);
    AssumptionSanityCheck(*generic);
}

void TypeChecker::TypeCheckerImpl::AddSuperClassObjectForClassDecl(ASTContext& ctx)
{
    std::vector<Symbol*> syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::CLASS_DECL, Sort::posAsc);
    for (auto& sym : syms) {
        CJC_ASSERT(sym && sym->node && sym->node->astKind == ASTKind::CLASS_DECL);
        auto cd = StaticAs<ASTKind::CLASS_DECL>(sym->node);
        if (HasSuperClass(*cd)) {
            continue;
        }

        if (cd->IsJavaForeign() || cd->IsJavaExport()) {
            if (!AddJObjectSuperClassJavaInterop(ctx, *cd)) {
                AddObjectSuperClass(ctx, *cd);
            }
        } else {
            AddObjectSuperClass(ctx, *cd);
        }
    }
}

void TypeChecker::TypeCheckerImpl::AddSuperInterfaceForClassLikeDecl(ASTContext& ctx)
{
    // TODO: move it to Interop::ObjC
    std::vector<Symbol*> syms = SearchSymbol::GetAllDecls(ctx);
    for (auto& sym : syms) {
        CJC_ASSERT(sym && sym->node);
        if (!sym->node->TestAnyAttr(Attribute::OBJ_C_FOREIGN, Attribute::OBJ_C_EXPORT)) {
            continue;
        }

        if (auto classLikeDecl = As<ASTKind::CLASS_LIKE_DECL>(sym->node); classLikeDecl) {
            AddObjCIdSuperInterfaceObjCInterop(ctx, *classLikeDecl);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CollectAndCheckAssumption(ASTContext& ctx)
{
    std::vector<Symbol*> syms = SearchSymbol::GetGenericCandidates(ctx);
    for (auto& sym : syms) {
        if (auto decl = AST::As<ASTKind::DECL>(sym->node); decl) {
            CollectAssumption(ctx, *decl);
        }
    }
    IgnoreAssumptionForTypeAliasDecls(ctx);
    AddAssumptionForExtendDecls(ctx);
    for (auto& sym : syms) {
        if (auto decl = AST::As<ASTKind::DECL>(sym->node); decl) {
            CheckAssumption(ctx, *decl);
        }
    }
}

void TypeChecker::TypeCheckerImpl::TypeAliasCircleCheck(const ASTContext& ctx)
{
    if (ctx.curPackage->TestAttr(Attribute::IMPORTED)) {
        return; // Alias dependency check can be ignored for imported package.
    }
    std::vector<Symbol*> syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::TYPE_ALIAS_DECL, Sort::posAsc);
    for (auto& sym : syms) {
        if (auto tad = AST::As<ASTKind::TYPE_ALIAS_DECL>(sym->node); tad) {
            std::deque<Ptr<Decl>> path;
            CheckTypeAliasCycleForOneDecl(*tad, path);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckTypeAliasCycleForOneType(Type& type, std::deque<Ptr<Decl>>& path)
{
    switch (type.astKind) {
        case ASTKind::REF_TYPE: {
            auto rt = StaticAs<ASTKind::REF_TYPE>(&type);
            if (rt->ref.target && rt->ref.target->astKind == ASTKind::TYPE_ALIAS_DECL) {
                CheckTypeAliasCycleForOneDecl(*StaticAs<ASTKind::TYPE_ALIAS_DECL>(rt->ref.target), path);
            }
            break;
        }
        case ASTKind::QUALIFIED_TYPE: {
            auto qt = StaticAs<ASTKind::QUALIFIED_TYPE>(&type);
            if (qt->target && qt->target->astKind == ASTKind::TYPE_ALIAS_DECL) {
                CheckTypeAliasCycleForOneDecl(*StaticAs<ASTKind::TYPE_ALIAS_DECL>(qt->target), path);
            }
            break;
        }
        default:
            break;
    }
}

void TypeChecker::TypeCheckerImpl::CheckTypeAliasCycleForTypeArgsRecursively(
    std::vector<Ptr<Type>>& typeArgs, std::deque<Ptr<Decl>>& path)
{
    for (auto type : typeArgs) {
        if (type == nullptr) {
            continue;
        }
        CheckTypeAliasCycleForOneType(*type, path);
    }
}

void TypeChecker::TypeCheckerImpl::CheckTypeAliasCycleForOneDecl(TypeAliasDecl& tad, std::deque<Ptr<Decl>>& path)
{
    if (tad.checkFlag == InheritanceVisitStatus::VISITING) {
        // Found a cycle; mark every decl in this cycle.
        auto diagInfo = ConstructDiagInfoForCycle(tad, path);
        diag.Diagnose(tad, DiagKind::sema_typealias_cycle, diagInfo.c_str());
        return;
    }
    tad.checkFlag = InheritanceVisitStatus::VISITING;
    path.push_back(&tad);
    std::vector<Ptr<Type>> typeArgs;
    GetTypeArgsOfType(tad.type.get(), typeArgs);
    CheckTypeAliasCycleForTypeArgsRecursively(typeArgs, path);
    path.pop_back();
    tad.checkFlag = InheritanceVisitStatus::VISITED;
}

void TypeChecker::TypeCheckerImpl::StructDeclCircleOrDupCheckForOneSymbol(ASTContext& ctx, const Symbol& sym)
{
    CJC_NULLPTR_CHECK(sym.node);
    switch (sym.node->astKind) {
        case ASTKind::CLASS_DECL: {
            auto cd = StaticAs<ASTKind::CLASS_DECL>(sym.node);
            // Do duplicate interfaces implementation check.
            CheckDupInterfaceInStructDecl(*cd);
            // Check if there is inheritance cycle.
            std::deque<Ptr<Decl>> path{};
            CheckInheritanceCycleDFS(ctx, *cd, path);
            break;
        }
        case ASTKind::INTERFACE_DECL: {
            auto id = StaticAs<ASTKind::INTERFACE_DECL>(sym.node);
            // Do duplicate interfaces implementation check.
            CheckDupInterfaceInStructDecl(*id);
            // Check if there is inheritance cycle.
            std::deque<Ptr<Decl>> path{};
            CheckInheritanceCycleDFS(ctx, *id, path);
            break;
        }
        case ASTKind::STRUCT_DECL:
        case ASTKind::ENUM_DECL: {
            auto d = RawStaticCast<InheritableDecl*>(sym.node);
            CheckDupInterfaceInStructDecl(*d);
            MarkInvalidInheritanceForNonClassLike(*d);
            break;
        }
        default:
            break;
    }
}

void TypeChecker::TypeCheckerImpl::StructDeclCircleOrDupCheck(ASTContext& ctx)
{
    std::vector<Symbol*> syms = SearchSymbol::GetAllStructDecls(ctx);
    for (auto& sym : syms) {
        StructDeclCircleOrDupCheckForOneSymbol(ctx, *sym);
    }
}

void TypeChecker::TypeCheckerImpl::CheckDupInterfaceInStructDecl(InheritableDecl& decl)
{
    if (!decl.GetTy().IsCorrect()) {
        return;
    }
    // Do not check for decl's related extend decls in precheck step.
    CheckInstDupSuperInterfaces(decl, decl, {}, false);
}

template <typename T>
void TypeChecker::TypeCheckerImpl::CheckInheritanceCycleHelper(
    ASTContext& ctx, const Decl& decl, const Type& te, std::deque<Ptr<Decl>>& path, Ptr<ExtendDecl> extendDecl)
{
    if (te.astKind == ASTKind::REF_TYPE || te.astKind == ASTKind::QUALIFIED_TYPE) {
        auto target = te.GetTarget();
        if (auto tad = DynamicCast<TypeAliasDecl*>(target); tad && tad->type) {
            if (tad->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
                return;
            }
            CheckInheritanceCycleHelper<T>(ctx, decl, *tad->type, path, extendDecl);
        } else if (target && target->checkFlag != InheritanceVisitStatus::VISITED) {
            CheckInheritanceCycleDFS(ctx, *target, path, extendDecl);
        }
    } else {
        diag.Diagnose(decl, DiagKind::sema_inheritance_non_ref_type, decl.identifier.Val());
    }
}

void TypeChecker::TypeCheckerImpl::CheckInheritanceCycleWithExtend(
    ASTContext& ctx, const InheritableDecl& decl, std::deque<Ptr<Decl>>& path)
{
    std::set<Ptr<ExtendDecl>> extends = typeManager.GetDeclExtends(decl);
    for (auto& extend : extends) {
        for (auto& it : extend->inheritedTypes) {
            it->SetTy(GetTyFromASTType(ctx, it.get()));
            auto target = Ty::GetDeclPtrOfTy(it->GetTy());
            if (!Is<InterfaceDecl>(target)) {
                CheckInheritanceCycleHelper<Ptr<InterfaceDecl>>(ctx, decl, *it, path, extend);
            } else if (target->checkFlag != InheritanceVisitStatus::VISITED) {
                CheckInheritanceCycleDFS(ctx, *target, path, extend);
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckInheritanceCycleDFS(
    ASTContext& ctx, Decl& decl, std::deque<Ptr<Decl>>& path, Ptr<ExtendDecl> extendDecl)
{
    if (decl.checkFlag == InheritanceVisitStatus::VISITING) {
        CheckInheritanceCycleDFSHandleVisiting(decl, path, extendDecl);
        return;
    }

    decl.checkFlag = InheritanceVisitStatus::VISITING;
    path.push_back(&decl);

    if (auto cld = DynamicCast<ClassLikeDecl*>(&decl); cld) {
        for (auto& it : cld->inheritedTypes) {
            auto target = Ty::GetDeclPtrOfTy(it->GetTy());
            if (!target || !target->IsNominalDecl()) {
                CheckInheritanceCycleHelper<Ptr<ClassLikeDecl>>(ctx, decl, *it, path, extendDecl);
            } else if (target->checkFlag != InheritanceVisitStatus::VISITED) {
                CheckInheritanceCycleDFS(ctx, *target, path, extendDecl);
            }
        }
        CheckInheritanceCycleWithExtend(ctx, *cld, path);
    }

    path.pop_back();
    decl.checkFlag = InheritanceVisitStatus::VISITED;
}

void TypeChecker::TypeCheckerImpl::CheckInheritanceCycleDFSHandleVisiting(
    const Decl& decl, const std::deque<Ptr<Decl>>& path, Ptr<const ExtendDecl> extendDecl)
{
    // Found a cycle; mark every decl in this cycle.
    auto str = ConstructDiagInfoForCycle(decl, path);
    diag.Diagnose((extendDecl == nullptr) ? decl : *extendDecl, DiagKind::sema_inheritance_cycle, str);
}

void TypeChecker::TypeCheckerImpl::IgnoreAssumptionForTypeAliasDecls(const ASTContext& ctx) const
{
    std::vector<Symbol*> syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::TYPE_ALIAS_DECL, Sort::posAsc);
    for (auto& sym : syms) {
        if (auto tad = AST::As<ASTKind::TYPE_ALIAS_DECL>(sym->node); tad && tad->type && tad->generic) {
            for (auto& tp : tad->generic->typeParameters) {
                if (auto genTy = StaticCast<GenericsTy*>(tp->DataTy())) {
                    genTy->isAliasParam = true;
                }
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::AddAssumptionForExtendDecls(ASTContext& ctx)
{
    std::vector<Symbol*> syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::EXTEND_DECL, Sort::posAsc);
    for (auto& sym : syms) {
        if (auto ed = AST::As<ASTKind::EXTEND_DECL>(sym->node); ed) {
            if (ed->extendedType && ed->generic) {
                AddAssumptionForType(ctx, *ed->extendedType, *ed->generic);
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::AddUpperBoundOnTypeParameters(
    ASTContext& ctx, const Generic& generic, const Decl& typeTarget, MultiTypeSubst& revTypeMapping,
    TyVarUB& allAssumptionMap, const TypeSubst& typeArgAppliedMap)
{
    for (auto& typeParameter : generic.typeParameters) {
        auto genericTy = StaticCast<GenericsTy>(typeParameter->DataTy());
        if (genericTy == nullptr) {
            continue;
        }
        auto aliasedTypeGeneric = typeTarget.GetGeneric();
        if (aliasedTypeGeneric == nullptr) {
            continue;
        }
        auto assumedUpperBounds = aliasedTypeGeneric->assumptionCollection;
        GetAllAssumptions(assumedUpperBounds, allAssumptionMap);
        auto constraintTys = revTypeMapping[genericTy];
        UpperBounds constraints;
        for (auto it : constraintTys) {
            auto uppers = allAssumptionMap[StaticCast<GenericsTy*>(it)];
            constraints.merge(uppers);
        }
        std::set<DataTy> upperBoundsForParam;
        std::for_each(constraints.begin(), constraints.end(),
            [this, &ctx, &constraintTys, &genericTy, &typeArgAppliedMap, &upperBoundsForParam](auto ty) {
                DataTy instTy = typeManager.GetInstantiatedTy(ty.Ty(), typeArgAppliedMap);
                if (Ty::IsTyCorrect(instTy)) {
                    upperBoundsForParam.insert(instTy);
                    for (auto it : constraintTys) {
                        auto srcBlames = ctx.gcBlames[{it}][ty];
                        ctx.gcBlames[{genericTy}][instTy].merge(srcBlames);
                    }
                }
            });
        genericTy->upperBounds.insert(upperBoundsForParam.begin(), upperBoundsForParam.end());
    }
}

void TypeChecker::TypeCheckerImpl::AddAssumptionForType(ASTContext& ctx, const Type& type, Generic& generic)
{
    if (type.astKind != ASTKind::REF_TYPE && type.astKind != ASTKind::QUALIFIED_TYPE) {
        return;
    }
    auto aliasedTypeTarget = TypeCheckUtil::GetRealTarget(type.GetTarget());
    if (!aliasedTypeTarget || !type.GetTy() || type.GetTy()->typeArgs.empty()) {
        return;
    }
    size_t originalConstraintCount = generic.genericConstraints.size();
    MultiTypeSubst revTypeMapping;
    TyVarUB allAssumptionMap;
    GetRevTypeMapping(aliasedTypeTarget->GetTy()->typeArgs, type.GetTy()->typeArgs, revTypeMapping);
    auto typeArgAppliedMap = GetGenericTysToInstTysMapping(aliasedTypeTarget->GetTy(), type.GetTy());
    AddUpperBoundOnTypeParameters(
        ctx, generic, *aliasedTypeTarget, revTypeMapping, allAssumptionMap, typeArgAppliedMap);
    CreateGenericConstraints(generic);
    for (size_t i = originalConstraintCount; i < generic.genericConstraints.size(); ++i) {
        generic.genericConstraints[i]->isImplicitlyIntroduced = true;
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckMacroRedefinition(const std::vector<Ptr<FuncDecl>>& funcs) const
{
    std::vector<Ptr<FuncDecl>> macroVec;
    std::for_each(funcs.begin(), funcs.end(), [&macroVec](auto func) {
        if (func->TestAttr(Attribute::MACRO_FUNC) && !func->TestAttr(Attribute::COMPILER_ADD)) {
            macroVec.emplace_back(func);
        }
    });
    if (macroVec.size() <= 1) {
        return;
    }
    bool invalid = std::any_of(
        macroVec.begin(), macroVec.end(), [](auto fd) { return !fd->funcBody || fd->funcBody->paramLists.empty(); });
    if (invalid) {
        return;
    }
    size_t cnt0 = macroVec[0]->funcBody->paramLists.front().get()->params.size();
    size_t cnt1 = macroVec[1]->funcBody->paramLists.front().get()->params.size();
    // Allow one attribute macro and one non-attribute macro.
    // 2 means a threshold
    if ((macroVec.size() == 2 && cnt0 == cnt1) || macroVec.size() > 2) {
        for (auto md : macroVec) {
            (void)ci->diag.Diagnose(*md, DiagKind::sema_expand_macro_redefinition, md->identifier.Val().c_str());
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckFuncRedefinitionForEnum(const std::vector<Ptr<FuncDecl>>& funcs)
{
    CJC_ASSERT(!funcs.empty()); // Caller guarantees.
    if (funcs[0]->outerDecl == nullptr || funcs[0]->outerDecl->astKind != ASTKind::ENUM_DECL) {
        return;
    }
    auto ed = StaticAs<ASTKind::ENUM_DECL>(funcs[0]->outerDecl);
    std::unordered_set<size_t> paramNum;
    std::unordered_map<std::string, Ptr<const Decl>> ctorNames;
    std::for_each(ed->constructors.begin(), ed->constructors.end(),
        [&ctorNames](auto& decl) { ctorNames.emplace(std::make_pair(decl->identifier, decl.get())); });
    for (auto func : funcs) {
        if (!func->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
            // Member functions in enum cannot have same name with enum constructor.
            auto iter = ctorNames.find(func->identifier);
            if (iter != ctorNames.cend()) {
                DiagRedefinitionWithFoundNode(diag, *func, *iter->second);
            }
            continue;
        }
        // Function redefinition check is moved to precheck when the ty of function is not set, because the
        // return type need to be inferred in type check stage.
        auto paramTys = GetParamTys(*func);
        if (paramNum.find(paramTys.size()) != paramNum.end()) {
            diag.Diagnose(*func, DiagKind::sema_duplicated_item_in_enum,
                func->identifier.Val().c_str(), ed->identifier.Val().c_str());
        } else {
            paramNum.insert(paramTys.size());
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckFuncRedefinitionForFFI(const std::vector<Ptr<FuncDecl>>& funcs)
{
    std::vector<Ptr<FuncDecl>> nativeDuplicates;
    std::copy_if(funcs.begin(), funcs.end(), std::back_inserter(nativeDuplicates),
        [](Ptr<const FuncDecl> fd) {
            return fd->TestAnyAttr(Attribute::FOREIGN, Attribute::C) &&
                !Native::FFI::ArkTS::IsArkTSDecl(*fd);
        });
    if (nativeDuplicates.size() <= 1) {
        return;
    }
    for (size_t i = 1; i < nativeDuplicates.size(); ++i) {
        auto fd = nativeDuplicates[i];
        if (fd->ShouldDiagnose() && !fd->TestAttr(Attribute::CONSTRUCTOR)) {
            DiagRedefinitionWithFoundNode(diag, *fd, *nativeDuplicates[0]);
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckFuncStaticConflict(const std::vector<Ptr<FuncDecl>>& funcs)
{
    std::vector<Ptr<FuncDecl>> staticFuncs;
    std::copy_if(funcs.begin(), funcs.end(), std::back_inserter(staticFuncs), [](Ptr<const FuncDecl> fd) {
        return fd->TestAttr(Attribute::STATIC) && !fd->TestAttr(Attribute::CONSTRUCTOR);
    });
    Ptr<FuncDecl> firstNonStatic = nullptr;
    for (const auto& func : funcs) {
        if (!func->TestAttr(Attribute::STATIC) && !func->TestAttr(Attribute::CONSTRUCTOR)) {
            firstNonStatic = func;
            break;
        }
    }
    if (!staticFuncs.empty() && firstNonStatic) {
        for (const auto& func : staticFuncs) {
            DiagStaticAndNonStaticOverload(diag, *func, *firstNonStatic);
        }
    }
}

bool TypeChecker::TypeCheckerImpl::PreCheckFuncRedefinitionWithSameSignature(
    std::vector<Ptr<FuncDecl>> funcs, bool needReportErr)
{
    bool ret = false;
    while (funcs.size() > 1) {
        auto it = funcs.begin();
        auto it1 = std::partition(it, funcs.end(), [&it, this](Ptr<FuncDecl> fd) {
            // Function redefinition check is moved to PreCheck when the ty of function is not set, because the
            // return type need to be inferred in type check stage.
            // Get substituteMap S = [X11 -> X21, ..., X1n -> X2m]. from '*it' to 'fd' if exists.
            TypeSubst substituteMap = GetSubstituteMap(typeManager, **it, *fd);
            bool visibilityMatch = true;
            // Private functions in different files are not considered redefinitions.
            bool bothTopLevel = !fd->IsMemberDecl() && !(*it)->IsMemberDecl();
            bool bothPrivate = fd->TestAttr(Attribute::PRIVATE) && (*it)->TestAttr(Attribute::PRIVATE);
            if (bothTopLevel && bothPrivate) {
                CJC_NULLPTR_CHECK(fd->curFile);
                CJC_NULLPTR_CHECK((*it)->curFile);
                if (*(fd->curFile) != *((*it)->curFile)) {
                    visibilityMatch = false;
                }
            }
            // 'this' parameter modal participates in signature identity.
            // Otherwise, overloads that only differ by `this @local...` will be treated as conflicting.
            auto paramTys1 = GetParamTys(**it);
            auto paramTys2 = GetParamTys(*fd);
            if (TypeManager::HasThisParam(*fd) && TypeManager::HasThisParam(**it)) {
                auto this1 = typeManager.GetThisParamTy(**it);
                auto this2 = typeManager.GetThisParamTy(*fd);
                if (typeManager.CheckTypeCompatibility(this1, this2, false) != TypeCompatibility::IDENTICAL) {
                    return false;
                }
            }
            return visibilityMatch && typeManager.IsFuncParameterTypesIdentical(paramTys1, paramTys2, substituteMap) &&
                fd->TestAttr(Attribute::STATIC) == (*it)->TestAttr(Attribute::STATIC) &&
                fd->TestAttr(Attribute::CONSTRUCTOR) == (*it)->TestAttr(Attribute::CONSTRUCTOR) &&
                fd->TestAttr(Attribute::MAIN_ENTRY) == (*it)->TestAttr(Attribute::MAIN_ENTRY) &&
                !IsSameDeserializedFunction(*fd, **it);
        });
        std::vector<Ptr<FuncDecl>> sameSigFuncs;
        std::copy(funcs.begin(), it1, std::back_inserter(sameSigFuncs));
        if (sameSigFuncs.size() > 1) {
            if (needReportErr) {
                DiagOverloadConflict(diag, sameSigFuncs);
            }
            ret = true;
        }
        // All processed.
        if (it1 == funcs.end()) {
            break;
        }
        // No ty case, force push.
        if (sameSigFuncs.empty()) {
            sameSigFuncs.emplace_back(*it1++);
        }
        std::copy(it1, funcs.end(), funcs.begin());
        funcs.resize(funcs.size() - sameSigFuncs.size());
    }
    return ret;
}

void TypeChecker::TypeCheckerImpl::PreCheckFuncRedefinition(const ASTContext& ctx)
{
    // Redefinition check can be ignored for imported package or package generate by cjogen.
    if (ctx.curPackage->TestAnyAttr(Attribute::IMPORTED, Attribute::TOOL_ADD)) {
        return; // Redefinition check can be ignored for imported package.
    }
    auto syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::FUNC_DECL);
    // Redefinition candidates.
    std::map<Names, std::vector<Ptr<FuncDecl>>> candidates;
    for (auto sym : syms) {
        if (!sym->node || sym->node->TestAttr(Attribute::MACRO_INVOKE_FUNC)) {
            continue; // Do not collect invalid/macro expanded node.
        }
        std::string scopeName = ScopeManagerApi::GetScopeNameWithoutTail(sym->scopeName);
        auto names = std::make_pair(GetNormalizedName(*sym), scopeName);
        auto fd = StaticAs<ASTKind::FUNC_DECL>(sym->node);
        if (fd->propDecl) {
            continue; // Do not check for property's getter/setter.
        }
        if (candidates.find(names) != candidates.end()) {
            candidates[names].emplace_back(fd);
        } else {
            candidates[names] = {fd};
        }
    }
    MPTypeCheckerImpl::FilterOutCommonCandidatesIfSpecificExist(candidates);
    auto candidatesForImport = candidates;
    for (const auto& [names, funcs] : std::as_const(candidates)) {
        PreCheckMacroRedefinition(funcs);
        // Check Functions in the Enum.
        PreCheckFuncRedefinitionForEnum(funcs);
        // Check FFI function duplications.
        PreCheckFuncRedefinitionForFFI(funcs);
        // Check static and non-static duplications.
        PreCheckFuncStaticConflict(funcs);
        // Check same signature for both non-generic and generic functions.
        PreCheckFuncRedefinitionWithSameSignature(funcs);
    }
}

void TypeChecker::TypeCheckerImpl::CheckPropRedefinition(std::vector<PropDecl*>& props)
{
    if (props.size() <= 1) {
        return;
    }
    std::sort(props.begin(), props.end(),
        [](const PropDecl* a, const PropDecl* b) { return AST::CompNodeByPos(a, b); });
    // Skip props already marked broken by an earlier phase so they don't act as a broken baseline.
    props.erase(std::remove_if(props.begin(), props.end(),
        [](const PropDecl* pd) { return pd->TestAttr(Attribute::IS_BROKEN); }), props.end());
    if (props.size() <= 1) {
        return;
    }
    // At this point pd.GetTy() (the Decl's ty) is not set yet (PreSetDeclType runs later),
    // but pd.type->GetTy() is resolved by ResolveNames. Read modal and data ty from there.
    auto getModal = [](const PropDecl* pd) -> ModalInfo {
        if (pd->type) {
            return pd->type->modal.ToModalInfo();
        }
        return pd->TyMode();
    };
    auto getDataTy = [](const PropDecl* pd) -> DataTy {
        if (pd->type && pd->type->GetTy().IsCorrect()) {
            return pd->type->DataTy();
        }
        if (pd->GetTy().IsCorrect()) {
            return pd->DataTy();
        }
        return nullptr;
    };
    auto isCjmpCommonSpecificPair = [](const PropDecl& a, const PropDecl& b) {
        bool oneFromCommon = a.TestAttr(Attribute::FROM_COMMON_PART) != b.TestAttr(Attribute::FROM_COMMON_PART);
        return oneFromCommon && ((a.TestAttr(Attribute::COMMON) && b.TestAttr(Attribute::SPECIFIC)) ||
            (a.TestAttr(Attribute::SPECIFIC) && b.TestAttr(Attribute::COMMON)));
    };
    // Spec rules for same-name same-scope props:
    //  - different data type  => sema_prop_redefinition (overload must share data type)
    //  - same data type + same mode       => sema_redefinition (true duplicate)
    //  - same data type + different mode  => allowed overload (no error)
    // The first prop is the baseline for data-type comparison; seenModal[idx] tracks the
    // first prop of each modal so a duplicate (same data + same modal) is still caught.
    PropDecl* firstProp = props[0];
    DataTy firstData = getDataTy(firstProp);
    PropDecl* propForModal[MODAL_INFO_COUNT]{nullptr};
    propForModal[ToIndex(getModal(firstProp))] = firstProp;
    for (size_t i = 1; i < props.size(); ++i) {
        auto cur = props[i];
        auto curData = getDataTy(cur);
        bool sameData = (curData && firstData && curData == firstData) ||
            (curData == nullptr && firstData == nullptr);
        if (!sameData) {
            // Different data type: overload must share data type.
            auto builder = diag.DiagnoseRefactor(
                DiagKindRefactor::sema_prop_redefinition, *cur, MakeRangeForDeclIdentifier(*cur));
            builder.AddNote(*firstProp, MakeRangeForDeclIdentifier(*firstProp),
                "'" + cur->identifier.Val() + "' is previously declared here");
            continue;
        }
        // Same data type: a prop with the same modal as `cur` is a true duplicate; a
        // different modal is an allowed overload. Either way, record `cur` for its modal
        // so subsequent same-modal duplicates are reported against the earliest declaration.
        auto& prev = propForModal[ToIndex(getModal(cur))];
        if (prev) {
            if (!isCjmpCommonSpecificPair(*cur, *prev)) {
                DiagRedefinitionWithFoundNode(diag, *cur, *prev);
            }
        } else {
            prev = cur;
        }
    }
    // Static props cannot be overloaded by any other same-name prop (regardless of signature).
    for (int i{0}; i < MODAL_INFO_COUNT; ++i) {
        auto sp = propForModal[i];
        if (!sp || !sp->TestAttr(Attribute::STATIC) || sp->TestAttr(Attribute::HAS_BROKEN)) {
            continue;
        }
        bool overloaded = false;
        for (auto p : props) {
            if (p == sp || isCjmpCommonSpecificPair(*p, *sp)) {
                continue;
            }
            overloaded = true;
            break;
        }
        if (overloaded) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_static_prop_overload, *sp);
            sp->EnableAttr(Attribute::IS_BROKEN);
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckPropRedefinition(const ASTContext& ctx)
{
    // Redefinition check can be ignored for imported package or package generated by cjogen.
    if (ctx.curPackage->TestAnyAttr(Attribute::IMPORTED, Attribute::TOOL_ADD)) {
        return; // Redefinition check can be ignored for imported package.
    }
    auto syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::PROP_DECL);
    // Group same-name, same-scope props together (consistent with function redefinition grouping).
    std::map<Names, std::vector<PropDecl*>> candidates;
    for (auto sym : syms) {
        std::string scopeName = ScopeManagerApi::GetScopeNameWithoutTail(sym->scopeName);
        auto names = std::make_pair(GetNormalizedName(*sym), scopeName);
        auto pd = StaticAs<ASTKind::PROP_DECL>(sym->node);
        candidates[names].emplace_back(pd);
    }
    for (auto& [_, props] : candidates) {
        CheckPropRedefinition(props);
    }
}

namespace {
Ptr<ReturnExpr> GetDanglingReturn(const FuncParam& fp)
{
    Ptr<ReturnExpr> ret = nullptr;
    Walker(fp.assignment.get(), [&ret](Ptr<Node> node) {
        if (node->astKind == ASTKind::FUNC_BODY) {
            // We donot check recursively here, since the caller guarantees all the parameters are checked.
            return VisitAction::SKIP_CHILDREN;
        } else if (node->astKind == ASTKind::RETURN_EXPR) {
            ret = RawStaticCast<ReturnExpr*>(node);
            return VisitAction::STOP_NOW;
        } else {
            return VisitAction::WALK_CHILDREN;
        }
    }).Walk();
    return ret;
}

// A default-value desugar function of an @ArkTS foreign wrapper owns its return expression and must not be rebound to
// the wrapper's return type. ARKTS_FUNCTION_WRAPPER is the attribute PrepareTypeCheck sets on the wrapper declaration
// whose body LowerArkTSForeignFunctions generates.
bool IsArkTSWrapperDesugarReturn(const ReturnExpr& re)
{
    return re.refFuncBody && re.refFuncBody->funcDecl && re.refFuncBody->funcDecl->TestAttr(Attribute::HAS_INITIAL) &&
        re.refFuncBody->funcDecl->ownerFunc &&
        re.refFuncBody->funcDecl->ownerFunc->TestAttr(Attribute::ARKTS_FUNCTION_WRAPPER);
}
} // namespace

void TypeChecker::TypeCheckerImpl::CheckReturnAndJump(const ASTContext& ctx)
{
    auto syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::RETURN_EXPR);
    for (auto sym : syms) {
        CJC_ASSERT(sym && sym->node);
        auto re = StaticCast<ReturnExpr*>(sym->node);
        auto refFuncBody = GetCurFuncBody(ctx, sym->scopeName);
        if (refFuncBody) {
            if (refFuncBody->funcDecl && IsStaticInitializer(*refFuncBody->funcDecl)) {
                re->SetTy({TypeManager::GetInvalidTy()});
                (void)diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_return_in_static_init, *sym->node);
            } else if (!IsArkTSWrapperDesugarReturn(*re)) {
                // A default-value desugar function of an @ArkTS foreign wrapper owns its return
                // expression: the value is checked against the parameter type, never the
                // wrapper's return type. The wrapper body is generated after the symbol table
                // was built, so its desugar function shares the wrapper's scope gate and
                // resolving the owner from the scope name would walk out to the wrapper. Every
                // other declaration, in every language, keeps the rebinding below.
                re->refFuncBody = refFuncBody;
            }
        } else {
            re->SetTy({TypeManager::GetInvalidTy()});
            diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_return, *sym->node);
        }
    }
    auto paramSyms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::FUNC_PARAM);
    for (auto sym : paramSyms) {
        CJC_ASSERT(sym && sym->node);
        FuncParam& param = *StaticCast<FuncParam*>(sym->node);
        Ptr<ReturnExpr> re = GetDanglingReturn(param);
        if (re != nullptr) {
            re->refFuncBody = nullptr;
            re->SetTy({TypeManager::GetInvalidTy()});
            diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_return, *re);
        }
    }

    syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::JUMP_EXPR);
    for (auto sym : syms) {
        CJC_ASSERT(sym && sym->node);
        auto loop = ScopeManager::GetRefLoopSymbol(ctx, *sym->node);
        if (!loop) {
            diag.Diagnose(*sym->node, DiagKind::sema_invalid_loop_control);
            sym->node->SetTy({TypeManager::GetInvalidTy()});
        } else if (ScopeManager::GetCurSatisfiedSymbol(ctx, sym->scopeName,
            [](Symbol& candidate) { return candidate.node && candidate.node->astKind == ASTKind::EXCLAVE_EXPR; },
            [loop](Symbol& candidate) { return candidate.node == loop->node; })) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_jump_out_of_exclave, *sym->node);
            sym->node->SetTy({TypeManager::GetInvalidTy()});
        }
    }
}

void TypeChecker::TypeCheckerImpl::ReplaceThisTypeInFunc(const AST::FuncDecl& funcDecl)
{
    CJC_ASSERT(funcDecl.funcBody);
    // Parser guarantees 'This' only exist on the return type of function decl inside classBody.
    auto cd = DynamicCast<ClassDecl*>(funcDecl.outerDecl);
    if (cd == nullptr || !cd->GetTy().IsCorrect()) {
        return;
    }
    // Replace ThisType to RefType.
    if (auto thisType = DynamicCast<ThisType*>(funcDecl.funcBody->retType.get())) {
        auto rt = MakeOwned<RefType>();
        rt->ref.target = cd;
        rt->ref.identifier = "This";
        rt->ref.identifier.SetPos(thisType->begin, thisType->begin + std::string_view{"This"}.size());
        CopyBasicInfo(thisType, rt.get());
        rt->SetTy(
            {typeManager.GetClassThisTy(*cd, cd->GetTy()->TyArgs()), funcDecl.funcBody->retType->modal.ToModalInfo()});
        funcDecl.funcBody->retType = std::move(rt);
    }
}

void TypeChecker::TypeCheckerImpl::SetThisParamType(AST::FuncDecl& fd)
{
    if (!fd.funcBody || fd.funcBody->paramLists.empty()) {
        return;
    }
    auto& thisParam = fd.funcBody->paramLists[0]->thisParam;
    if (!thisParam) {
        return;
    }
    auto outer = fd.outerDecl;
    if (auto extendDecl = DynamicCast<ExtendDecl*>(outer)) {
        // alias is replace beforehand
        CJC_ASSERT(!Is<TypeAliasTy>(extendDecl->extendedType->DataTy()));
        outer = Ty::GetDeclPtrOfTy(extendDecl->extendedType->DataTy());
    }
    if (!outer) {
        // invalid this param pos, return
        return;
    }
    switch (outer->astKind) {
        case ASTKind::CLASS_DECL:
            thisParam->SetTy(
                {typeManager.GetClassThisTy(*StaticCast<ClassDecl*>(outer), {}), thisParam->modal.ToModalInfo()});
            break;
        case ASTKind::STRUCT_DECL:
            thisParam->SetTy(
                {typeManager.GetStructTy(*StaticCast<StructDecl*>(outer), {}), thisParam->modal.ToModalInfo()});
            break;
        case ASTKind::INTERFACE_DECL:
            thisParam->SetTy(
                {typeManager.GetInterfaceTy(*StaticCast<InterfaceDecl*>(outer), {}), thisParam->modal.ToModalInfo()});
            break;
        case ASTKind::ENUM_DECL:
            thisParam->SetTy(
                {typeManager.GetEnumTy(*StaticCast<EnumDecl*>(outer), {}), thisParam->modal.ToModalInfo()});
            break;
        default:
            // outer is func, this is also invalid
            return;
    }
}

void TypeChecker::TypeCheckerImpl::PreSetDeclType(const ASTContext& ctx)
{
    // 1. Set user defined enum constructor's type.
    auto syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::ENUM_DECL);
    for (auto sym : syms) {
        CJC_ASSERT(sym && sym->node);
        auto ed = StaticCast<EnumDecl*>(sym->node);
        for (auto& constructor : ed->constructors) {
            SetEnumEleTy(*constructor);
        }
    }
    // 2. Set user defined varDecl and propDecl's type.
    syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::VAR_DECL);
    auto propSyms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::PROP_DECL);
    syms.insert(syms.end(), propSyms.begin(), propSyms.end());
    for (auto sym : syms) {
        CJC_ASSERT(sym && sym->node);
        auto vd = StaticCast<VarDecl*>(sym->node);
        if (vd->type && vd->type->GetTy().IsCorrect()) {
            vd->SetTy(vd->type->GetTy());
        }
    }
    // 3. Set user defined function parameter's types (must exist), and function return type if written.
    syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::FUNC_DECL);
    for (auto sym : syms) {
        CJC_ASSERT(sym && sym->node);
        auto fd = StaticCast<FuncDecl*>(sym->node);
        CJC_NULLPTR_CHECK(fd->funcBody);
        ReplaceThisTypeInFunc(*fd); // Always need to update node of ThisType.
        if (fd->GetTy().IsCorrect()) {
            continue; // Do not replace valid ty.
        }
        SetThisParamType(*fd);
        auto paramTys = GetFuncBodyParamTys(*fd->funcBody);
        ModalTy retTy{TypeManager::GetQuestTy()};
        if (fd->TestAttr(Attribute::CONSTRUCTOR)) {
            // Static init has return type of unit. Instance init has return type of current typeDecl.
            retTy = fd->TestAttr(Attribute::STATIC)
                ? ModalTy{TypeManager::GetPrimitiveTy(TypeKind::TYPE_UNIT)}
                : (fd->outerDecl && fd->outerDecl->IsNominalDecl()
                ? fd->outerDecl->GetTy() : ModalTy{TypeManager::GetInvalidTy()});
            retTy = retTy.With(GetThisParamModal(*fd));
            fd->SetTy({typeManager.GetFunctionTy(paramTys, retTy)});
            continue;
        }
        if (fd->funcBody->retType) {
            retTy = fd->funcBody->retType->GetTy();
        } else if (fd->funcBody->body && fd->funcBody->body->body.empty()) {
            retTy = ModalTy{TypeManager::GetPrimitiveTy(TypeKind::TYPE_UNIT)};
        }
        bool isCFunc =
            fd->funcBody->TestAttr(Attribute::C) || (IsExternalForeign(*fd) && IsUnsafeBackend(backendType));
        bool hasVariableLenArg = fd->hasVariableLenArg ||
            (!fd->funcBody->paramLists.empty() && fd->funcBody->paramLists[0]->hasVariableLenArg);
        fd->SetTy({typeManager.GetFunctionTy(paramTys, retTy, {isCFunc, false, hasVariableLenArg})});
        if (fd->TestAttr(Attribute::IS_CHECK_VISITED)) {
            fd->funcBody->SetTy(fd->GetTy());
        }
        if (fd->modal.HasLocal()) {
            fd->SetTy(fd->GetTy().With(fd->modal.ToModalInfo()));
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckUsage(ASTContext& ctx, Package& pkg)
{
    // NOTE: processing order is important.
    // Build enum constructors map.
    BuildImportedEnumConstructorMap(ctx);
    BuildEnumConstructorMap(ctx);
    // Resolve all type names.
    ResolveNames(ctx);
    RegisterDirectSubtypes(ctx);
    // Default-param desugar funcs already exist; attach exclave now that param tys are resolved.
    Utils::ProfileRecorder::Start("PreCheck", "AttachDefaultParamExclave");
    AttachExclaveToDefaultParamFunctions(pkg);
    Utils::ProfileRecorder::Stop("PreCheck", "AttachDefaultParamExclave");
    // Build and check extend decls for each type.
    BuildExtendMap(ctx);

    mpImpl->UpdateSpecificMemberGenericTy(
        ctx, [](ASTContext& ctx, ASTKind kind) { return SearchSymbol::GetSymsByASTKind(ctx, kind); });
    // Check duplicate interface inheritance for nominal decls. NOTE: Should resolve typeAlias first.
    StructDeclCircleOrDupCheck(ctx);
    // Check and set member's basic attributes.
    CheckAllDeclAttributes(ctx);
    // Add Object as super class for class declaration.
    AddSuperClassObjectForClassDecl(ctx);
    // Add super interface for class declaration.
    AddSuperInterfaceForClassLikeDecl(ctx);
    // Collector assumption collection of generic declaration.
    CollectAndCheckAssumption(ctx);
    // Check extend generic param & reset inheritance checking flag.
    CheckExtendRules(ctx);
    PreCheckFuncRedefinition(ctx);
    PreCheckPropRedefinition(ctx);
    // Check return and jump expressions.
    CheckReturnAndJump(ctx);
    // Preset user defined types of decls, must before sema check to reduce circular synthesis.
    PreSetDeclType(ctx);
    // Check invalid inherit of class, struct, enum, interface.
    PreCheckInvalidInherit(ctx, pkg);

    // Check for CJMP decls
    mpImpl->PreCheck4CJMP(pkg);
}

void TypeChecker::TypeCheckerImpl::PreCheckInvalidInherit(const ASTContext& ctx, const AST::Package& pkg)
{
    if (pkg.TestAttr(Attribute::IMPORTED)) {
        return;
    }
    auto inheritableDecls = SearchSymbol::GetAllStructDecls(ctx);
    for (auto sym : inheritableDecls) {
        CJC_NULLPTR_CHECK(sym);
        CJC_NULLPTR_CHECK(sym->node);
        auto id = DynamicCast<InheritableDecl*>(sym->node);
        if (id == nullptr) {
            continue;
        }
        // For ExtendDecl, we check it in `CheckExtendInterfaces`, so we dont't check it here.
        if (id->astKind == ASTKind::EXTEND_DECL) {
            continue;
        }
        DiagKind kind = id->astKind == ASTKind::INTERFACE_DECL ? DiagKind::sema_interface_is_not_inheritable
                                                               : DiagKind::sema_interface_is_not_implementable;
        for (auto& it : id->inheritedTypes) {
            if (!Ty::IsTyCorrect(it->GetTy())) {
                continue;
            }
            if (it->GetTy()->IsCType()) {
                diag.Diagnose(*it, kind, CTYPE_NAME);
            }
            if (typeManager.IsCopyInterfaceTy(it->DataTy())) {
                if (id->astKind == ASTKind::STRUCT_DECL) {
                    StaticCast<StructDecl>(id)->SetIsCopyType();
                } else {
                    diag.Diagnose(*it, kind, std::string{COPY_NAME});
                }
            }
        }
    }
}

namespace {
inline constexpr bool IsTypeDeclKind(ASTKind kind) noexcept
{
    return kind == ASTKind::CLASS_DECL || kind == ASTKind::STRUCT_DECL || kind == ASTKind::ENUM_DECL ||
        kind == ASTKind::INTERFACE_DECL || kind == ASTKind::EXTEND_DECL || kind == ASTKind::BUILTIN_DECL;
}

inline constexpr bool IsMemberDeclKind(ASTKind kind) noexcept
{
    return kind == ASTKind::FUNC_DECL || kind == ASTKind::PROP_DECL || kind == ASTKind::VAR_DECL;
}

Ptr<Decl> GetTypeDecl(TypeManager& tyMgr, Ptr<Decl> d)
{
    if (auto ed = DynamicCast<ExtendDecl*>(d)) {
        auto target = ed->extendedType->GetTarget();
        if (!target) {
            return tyMgr.GetDummyBuiltInDecl(ed->extendedType->DataTy());
        }
        return GetRealTarget(target);
    } else {
        return d;
    }
}

Ptr<Decl> GetTypeDeclOfMember(TypeManager& tyMgr, const Decl& d)
{
    return GetTypeDecl(tyMgr, d.outerDecl);
}

MemSig MemDecl2Sig(Decl& d)
{
    if (auto fd = DynamicCast<FuncDecl*>(&d)) {
        auto generic = fd->GetGeneric();
        return MemSig{fd->identifier,
            false,
            fd->funcBody->paramLists[0]->params.size(),
            generic ? generic->typeParameters.size() : 0};
    } else {
        return MemSig{d.identifier, true};
    }
}
} // namespace

void TypeChecker::TypeCheckerImpl::CollectDeclsWithMember(Ptr<Package> pkg, ASTContext& ctx)
{
    std::unordered_map<Ptr<Decl>, std::unordered_set<MemSig, MemSigHash>> decl2Mems;
    std::unordered_set<Ptr<Decl>> allTops; // includes extendDecl needed for finding super types
    std::unordered_set<Ptr<Decl>> processedDecls;
    auto mapDecl = [this, &ctx, &decl2Mems](Ptr<Decl> d) {
        if (!IsMemberDeclKind(d->astKind)) {
            return;
        }
        auto sig = MemDecl2Sig(*d);
        auto top = GetTypeDeclOfMember(typeManager, *d);
        ctx.mem2Decls[sig].insert(top);
        decl2Mems[top].insert(sig);
        if (sig.genArity > 0) {
            sig.genArity = 0;
            ctx.mem2Decls[sig].insert(top);
            decl2Mems[top].insert(sig);
        }
    };
    auto collectDecl = [&allTops, &mapDecl, &processedDecls](Ptr<Decl> top) {
        if (!processedDecls.insert(top).second) {
            return;
        }
        if (IsTypeDeclKind(top->astKind)) {
            allTops.emplace(top);
        }
        for (auto& d : top->GetMemberDecls()) {
            mapDecl(d);
        }
    };
    // collect this package
    std::vector<Symbol*> syms = SearchSymbol::GetAllDecls(ctx);
    for (auto sym : syms) {
        collectDecl(StaticCast<Decl*>(sym->node));
    }
    // collect imported
    for (auto& file : pkg->files) {
        std::vector<Ptr<Decl>> importedDecls = importManager.GetAllImportedDecls(*file);
        for (auto decl : importedDecls) {
            collectDecl(decl);
        }
    }
    // collect builtin extends, which somehow is not included in imported
    for (auto& [_, tops] : typeManager.builtinTyToExtendMap) {
        for (auto top : tops) {
            collectDecl(top);
        }
    }

    // Members are not propagated to inherited types here, since it may take
    // too much time & memory; only remember accesible subtypes here.
    // Inherited members are computed on-demand.
    for (auto top : allTops) {
        auto realTop = GetTypeDecl(typeManager, top);
        if (auto inheritable = DynamicCast<InheritableDecl*>(top)) {
            for (auto sup : inheritable->GetAllSuperDecls()) {
                ctx.subtypeDeclsMap[sup].insert(realTop);
            }
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheck(const std::vector<Ptr<ASTContext>>& contexts)
{
    Utils::ProfileRecorder recorder("Pre TypeCheck", "PreCheck");
    // Support bindings from a previous compilation (incremental/LSP reuse of this checker)
    // refer to released AST nodes; clear them before any stage touches the new trees.
    arktsSupportRefs.clear();
    // NOTE: PreCheck should not contains any 'Synthesize' call.
    Utils::ProfileRecorder::Start("PreCheck", "CheckRedefinition");
    for (auto& ctx : contexts) {
        // Stage 1. Check redefinition except functions and build all pkgs declMap to accelerate look up.
        CheckRedefinition(*ctx);
    }
    Utils::ProfileRecorder::Stop("PreCheck", "CheckRedefinition");

    Utils::ProfileRecorder::Start("PreCheck", "ResolveDecls");
    for (auto& ctx : contexts) {
        // Stage 2: Set decl sema type without checking inside the decl body.
        ResolveDecls(*ctx);
    }
    Utils::ProfileRecorder::Stop("PreCheck", "ResolveDecls");
    // Resolve type alias separately after all user-defined type resolved.
    ResolveTypeAlias(contexts);
    // Before -> after ArkTS lowering: prepared, bodyless wrapper FuncDecls with
    // resolved alias declarations -> the same signatures with resolved scalar
    // types, generated glue Blocks, rebound references and collected locals.
    // ResolveTypeAlias must precede this step so an alias selects its scalar
    // conversion; ordinary body type checking consumes the resulting AST.
    // LowerArkTSVariables lives here too: it installs the foreign-let getter
    // bodies, so it belongs with the other lowering passes, not the annotation
    // check below.
    for (auto& ctx : contexts) {
        LowerArkTSClasses(*ctx);
        LowerArkTSForeignFunctions(*ctx);
        LowerArkTSVariables(*ctx);
    }

    // Clear extend related data before iteration of all packages.
    typeManager.ClearMapCache();
    // First part does not need sema check.
    // Collect all imported non-source extends before checking each package.
    BuildImportedExtendMap();
    Utils::ProfileRecorder::Start("PreCheck", "PreCheckUsage");
    for (auto& ctx : contexts) {
        // Phase: check annotation for FFI.
        PreCheckAnnoForFFI(*ctx->curPackage);
        PreCheckUsage(*ctx, *ctx->curPackage);
    }
    Utils::ProfileRecorder::Stop("PreCheck", "PreCheckUsage");
    PreCheckAllExtendInterface();
    // CHIR's closure conversion cannot be used without 'Object' class.
    // If '-no-prelude' is given, should check dependencies of class.
    if (ci->invocation.globalOptions.chirCC && !ci->invocation.globalOptions.implicitPrelude) {
        CheckCHIRClassDependencies();
    }
    // Hotfix. Update 'anyTy' in typeManger to real interface 'Any' type.
    UpdateAnyTy();
    UpdateCTypeTy();
}
