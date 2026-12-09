// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the marker which marks imported declarations used by a package.
 */

#include "UsedDeclMarker.h"

#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "OverrideFunctionResolver.h"
#include "TypeCheckUtil.h"

#include "cangjie/AST/Types.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Modules/ImportManager.h"
#include "cangjie/Modules/ModulesUtils.h"
#include "cangjie/Option/Option.h"
#include "cangjie/Sema/TypeManager.h"
#include "cangjie/Utils/ConstantsUtils.h"
#include "cangjie/Utils/ProfileRecorder.h"
#include "cangjie/Utils/Utils.h"

using namespace Cangjie;
using namespace AST;
using namespace TypeCheckUtil;

namespace {
void IterateTyWithArgs(
    ModalTy ty, const std::function<void(ModalTy)>& func, std::unordered_set<Ptr<Ty>>& visitedTys)
{
    if (!Ty::IsTyCorrect(ty) || !visitedTys.emplace(ty.Ty()).second) {
        return;
    }
    func(ty);
    for (auto& tyArg : ty->typeArgs) {
        IterateTyWithArgs(tyArg, func, visitedTys);
    }
}

void MarkAllImportedDecls(Package& pkg, unsigned walkerId)
{
    auto markImported = [](Ptr<Node> node) {
        if (auto decl = DynamicCast<Decl>(node); decl && decl->TestAttr(Attribute::IMPORTED)) {
            decl->isUsedImports = true;
        }
        return VisitAction::WALK_CHILDREN;
    };
    // Package traversal includes instantiated declarations, source imports and all nominal members.
    Walker(&pkg, walkerId, markImported).Walk();
    for (auto func : pkg.inlineFuncDecls) {
        Walker(func, walkerId, markImported).Walk();
    }
}

bool IsMemberOfGenericDecl(const FuncDecl& func)
{
    return func.outerDecl != nullptr && func.outerDecl->TestAttr(Attribute::GENERIC);
}

bool IsCPointerFrozenMember(const Decl& decl)
{
    if (decl.fullPackageName != CORE_PACKAGE_NAME || decl.astKind != ASTKind::FUNC_DECL ||
        !decl.HasAnno(AnnotationKind::FROZEN) || !decl.outerDecl || decl.outerDecl->astKind != ASTKind::EXTEND_DECL) {
        return false;
    }
    return StaticCast<ExtendDecl>(decl.outerDecl)->extendedType->GetTy()->IsPointer();
}

bool ParticipatesInOverride(FuncDecl& func, TypeManager& typeManager)
{
    if (func.outerDecl == nullptr) {
        return false;
    }
    auto seed = func.genericDecl ? StaticCast<FuncDecl*>(func.genericDecl) : &func;
    // The marker is executed serially, so its callers do not need the TypeManager-level lock here.
    // Using the resolver's set API keeps all top-most roots, instead of only the first one.
    auto roots = typeManager.GetOverrideResolver().GetTopOverriddenFuncs(*func.outerDecl->DataTy(), *seed);
    return !roots.empty();
}

/**
 * Members that must be kept regardless of references: layout variables, members emitted by
 * codegen/runtime, and every virtual/interface/override member. Override implementations are kept
 * unconditionally because the vtable generated in this package needs the implementation of every
 * slot, even when no call site is visible here.
 */
bool NeedsConservativeMemberRetention(Decl& member, TypeManager& typeManager)
{
    // The Java interop reference getter is generated into Java mirror types and called through the
    // mirror method tables rather than a source-level reference, so it has to be retained as well.
    if (member.astKind == ASTKind::FUNC_DECL && member.identifier.Val() == Interop::Java::JAVA_REF_GETTER_FUNC_NAME) {
        return true;
    }
    if (member.astKind == ASTKind::VAR_DECL && !member.TestAttr(Attribute::STATIC)) {
        return true;
    }
    if (member.TestAnyAttr(Attribute::INTERFACE_IMPL, Attribute::FINALIZER)) {
        return true;
    }
    if (auto func = DynamicCast<FuncDecl*>(&member); func && IsCPointerFrozenMember(*func)) {
        return true;
    }
    if (IsVirtualMember(member)) {
        return true;
    }
    bool overrides = false;
    WorkForMembers(member, [&typeManager, &overrides](Decl& decl) {
        auto func = DynamicCast<FuncDecl*>(&decl);
        overrides = overrides || (func != nullptr && ParticipatesInOverride(*func, typeManager));
    });
    return overrides;
}
} // namespace

UsedDeclMarker::UsedDeclMarker(const GlobalOptions& options, ImportManager& importManager, TypeManager& typeManager)
    : options(options), importManager(importManager), typeManager(typeManager)
{
}

bool UsedDeclMarker::TryMarkSymbolOnlyFuncDependencies(FuncDecl& func, unsigned walkerId)
{
    // Below O2 the package calls most imported functions through their symbols instead of compiling
    // their bodies. cjo may carry the source body of a @Frozen function, but AST2CHIR still treats it
    // as symbol-imported unless the CHIR optimization level is above O2; SRC_IMPORTED therefore does
    // not mean the body will be compiled. Marking such a body would keep its unrelated callees (e.g.
    // const helpers of the same type) alive through import pruning and CHIR for nothing.
    const bool cPointerExtendMember = func.outerDecl && func.outerDecl->astKind == ASTKind::EXTEND_DECL &&
        func.outerDecl->GetTy() && func.outerDecl->GetTy()->IsPointer();
    const bool mockGeneratedMember = func.outerDecl && func.outerDecl->TestAttr(Attribute::GENERATED_TO_MOCK);
    // The core decision (const / frozen / source-imported static init) is shared with AST2CHIR through
    // Modules::IsImportedDeclBodyCompiled. The remaining conditions are conservative extras: their bodies
    // are kept in the cjo for inlining/mock/C-ABI use and their dependencies must stay alive as well.
    const bool bodyCompiledHere = Modules::IsImportedDeclBodyCompiled(func, options) ||
        func.TestAnyAttr(Attribute::DEFAULT, Attribute::CONTAINS_MOCK_CREATION_CALL, Attribute::GENERATED_TO_MOCK) ||
        cPointerExtendMember || mockGeneratedMember ||
        (func.TestAttr(Attribute::SRC_IMPORTED) && !IsMemberOfGenericDecl(func));
    const bool symbolOnlyFunc = !options.enIncrementalCompilation &&
        options.optimizationLevel < GlobalOptions::OptimizationLevel::O2 && !bodyCompiledHere;
    if (!symbolOnlyFunc) {
        return false;
    }
    // Keep signature/default-argument/annotation dependencies without pulling in the implementation's
    // unrelated members.
    for (auto& annotation : func.annotations) {
        MarkUsedNode(annotation.get(), walkerId);
    }
    MarkUsedNode(func.annotationsArray.get(), walkerId);
    if (func.funcBody) {
        MarkUsedNode(func.funcBody->generic.get(), walkerId);
        MarkUsedNode(func.funcBody->retType.get(), walkerId);
        for (auto& parameters : func.funcBody->paramLists) {
            MarkUsedNode(parameters.get(), walkerId);
        }
    }
    return true;
}

void UsedDeclMarker::MarkImportedDeclUsed(Decl& decl, unsigned walkerId)
{
    decl.isUsedImports = true;
    // Property declarations of function declarations should be marked as used.
    if (auto func = DynamicCast<FuncDecl*>(&decl); func && func->propDecl) {
        func->propDecl->isUsedImports = true;
    }
    // If a member is used, then its enclosing type should be marked as used.
    if (decl.outerDecl) {
        MarkUsedNode(decl.outerDecl, walkerId);
    }
}

void UsedDeclMarker::MarkNominalDependencies(InheritableDecl& nominal, unsigned walkerId)
{
    // Annotation targets and custom annotation factories are translated after import filtering.
    for (auto& annotation : nominal.annotations) {
        MarkUsedNode(annotation.get(), walkerId);
    }
    MarkUsedNode(nominal.annotationsArray.get(), walkerId);

    // Keep the type's dependencies and layout without making every method reachable.
    MarkUsedNode(nominal.generic.get(), walkerId);
    for (auto& inheritedType : nominal.inheritedTypes) {
        MarkUsedNode(inheritedType.get(), walkerId);
    }
    if (auto extend = DynamicCast<ExtendDecl*>(&nominal); extend) {
        MarkUsedNode(extend->extendedType.get(), walkerId);
    }
    if (auto enumDecl = DynamicCast<EnumDecl*>(&nominal); enumDecl) {
        for (auto& ctor : enumDecl->constructors) {
            MarkUsedNode(ctor.get(), walkerId);
        }
    }
}

void UsedDeclMarker::MarkNominalRetentionMembers(InheritableDecl& nominal, unsigned walkerId)
{
    // Virtual/interface/override members are retained unconditionally: the vtable generated in this
    // package for the (possibly imported) type must fill every slot with its real implementation,
    // regardless of whether a call site is visible in this package.
    for (auto member : nominal.GetMemberDeclPtrs()) {
        if (!NeedsConservativeMemberRetention(*member, typeManager)) {
            continue;
        }
        MarkUsedNode(member, walkerId);
        if (auto prop = DynamicCast<PropDecl*>(member); prop) {
            // A previously visited accessor may already have marked the property itself.
            for (auto& getter : prop->getters) {
                MarkUsedNode(getter.get(), walkerId);
            }
            for (auto& setter : prop->setters) {
                MarkUsedNode(setter.get(), walkerId);
            }
        }
    }
}

void UsedDeclMarker::MarkImportedExtends(Decl& decl, unsigned walkerId)
{
    for (auto extend : typeManager.GetAllExtendsByTy(*decl.GetTy())) {
        if (extend == &decl || !extend->TestAttr(Attribute::IMPORTED)) {
            continue;
        }
        MarkUsedNode(extend, walkerId);
    }
}

VisitAction UsedDeclMarker::MarkUsedDecl(Ptr<Decl> decl, unsigned walkerId)
{
    // A referenced instantiated declaration implies that its generic declaration is used as well.
    if (decl->TestAttr(Attribute::GENERIC_INSTANTIATED) && decl->genericDecl &&
        decl->genericDecl->TestAttr(Attribute::IMPORTED)) {
        MarkUsedNode(decl->genericDecl, walkerId);
    }
    if (!decl->TestAttr(Attribute::IMPORTED)) {
        return VisitAction::WALK_CHILDREN;
    }
    if (decl->isUsedImports) {
        // Skip marked declarations to avoid infinite loops.
        return VisitAction::SKIP_CHILDREN;
    }
    MarkImportedDeclUsed(*decl, walkerId);
    if (auto func = DynamicCast<FuncDecl*>(decl); func && TryMarkSymbolOnlyFuncDependencies(*func, walkerId)) {
        return VisitAction::SKIP_CHILDREN;
    }
    if (!decl->IsNominalDecl()) {
        return VisitAction::WALK_CHILDREN;
    }
    auto nominal = StaticCast<InheritableDecl>(decl);
    MarkNominalDependencies(*nominal, walkerId);
    MarkNominalRetentionMembers(*nominal, walkerId);
    MarkImportedExtends(*decl, walkerId);
    return VisitAction::SKIP_CHILDREN;
}

void UsedDeclMarker::MarkUsedNode(Ptr<Node> node, unsigned walkerId)
{
    std::function<VisitAction(Ptr<Node>)> visit = [this, &walkerId, &visit](Ptr<Node> node) -> VisitAction {
        auto procTy = [&walkerId, &visit](ModalTy ty) {
            if (auto decl = Ty::GetDeclOfTy(ty)) {
                Walker(decl, walkerId, visit).Walk();
            }
        };
        IterateTyWithArgs(node->GetTy(), procTy, visitedTys);
        if (auto type = DynamicCast<Type*>(node); type && !Ty::IsInitialTy(type->aliasTy)) {
            IterateTyWithArgs(type->aliasTy, procTy, visitedTys);
        } else if (auto decl = DynamicCast<Decl*>(node); decl) {
            return MarkUsedDecl(decl, walkerId);
        } else if (auto arrayExpr = DynamicCast<ArrayExpr*>(node); arrayExpr && arrayExpr->initFunc) {
            Walker(arrayExpr->initFunc, walkerId, visit).Walk();
        } else if (auto arrayLit = DynamicCast<ArrayLit*>(node); arrayLit && arrayLit->initFunc) {
            Walker(arrayLit->initFunc, walkerId, visit).Walk();
        }
        Ptr<Decl> target = node->GetTarget();
        if (auto call = DynamicCast<CallExpr*>(node); call && call->resolvedFunction) {
            target = call->resolvedFunction;
        }
        if (target == nullptr) {
            return VisitAction::WALK_CHILDREN;
        }
        Walker(target, walkerId, visit).Walk();
        return VisitAction::WALK_CHILDREN;
    };
    Walker(node, walkerId, visit).Walk();
}

void UsedDeclMarker::MarkImplicitlyUsedDecls(unsigned walkerId)
{
    // Single table shared with eager generic instantiation (see TypeCheckUtil::GetImplicitRuntimeDecls).
    for (const auto& decl : TypeCheckUtil::GetImplicitRuntimeDecls()) {
        if (!decl.sancovOnly) {
            MarkImplicitDeclEntry(decl.typeName, decl.memberName, walkerId);
        }
    }
    if (options.IsSancovOptionEnabled()) {
        MarkSancovUsedMembers(walkerId);
    }
}

void UsedDeclMarker::MarkImplicitDeclEntry(
    std::string_view typeName, std::string_view memberName, unsigned walkerId)
{
    if (typeName.empty()) {
        // Top-level function referenced by codegen/runtime without explicit call sites in the AST.
        MarkUsedNode(importManager.GetCoreDecl(std::string(memberName)), walkerId);
        return;
    }
    auto typeDecl = importManager.GetCoreDecl(std::string(typeName));
    if (typeDecl == nullptr) {
        return;
    }
    for (auto member : typeDecl->GetMemberDeclPtrs()) {
        auto func = DynamicCast<FuncDecl*>(member);
        if (!func || !TypeCheckUtil::IsImplicitRuntimeMember(*func) || !func->funcBody ||
            func->funcBody->paramLists.empty()) {
            continue;
        }
        // Only parameterless constructors are emitted implicitly, overloads need real call sites.
        if (func->identifier.Val() == "init" && !func->funcBody->paramLists[0]->params.empty()) {
            continue;
        }
        MarkUsedNode(func, walkerId);
    }
}

void UsedDeclMarker::MarkMembersByName(Decl& decl, std::string_view name, unsigned walkerId)
{
    for (auto member : decl.GetMemberDeclPtrs()) {
        if (member->identifier == name) {
            MarkUsedNode(member, walkerId);
        }
    }
}

void UsedDeclMarker::MarkSancovUsedMembers(unsigned walkerId)
{
    // The sanitizer coverage pass inserts calls to these std.core members while building CHIR, i.e.
    // after this pass, so they have no call sites to drive the marking and must be kept explicitly.
    for (const auto& decl : TypeCheckUtil::GetImplicitRuntimeDecls()) {
        if (!decl.sancovOnly) {
            continue;
        }
        auto typeDecl = importManager.GetCoreDecl(std::string(decl.typeName));
        if (typeDecl == nullptr) {
            continue;
        }
        MarkMembersByName(*typeDecl, decl.memberName, walkerId);
        // Members declared in extensions (e.g. 'CString.size') are not part of the type body.
        if (!Ty::IsTyCorrect(typeDecl->GetTy())) {
            continue;
        }
        for (auto extend : typeManager.GetAllExtendsByTy(*typeDecl->GetTy())) {
            MarkMembersByName(*extend, decl.memberName, walkerId);
        }
    }
}

void UsedDeclMarker::MarkBuiltinExtends(unsigned walkerId)
{
    for (auto& [_, builtinExtends] : typeManager.builtinTyToExtendMap) {
        for (auto& extend : builtinExtends) {
            MarkUsedNode(extend, walkerId);
        }
    }
}

void UsedDeclMarker::MarkSourceFiles(Package& pkg, unsigned walkerId)
{
    for (auto& file : pkg.files) {
        MarkUsedNode(file.get(), walkerId);
    }
}

void UsedDeclMarker::MarkInstantiatedDecls(Package& pkg, unsigned walkerId)
{
    // Declarations materialized during generic instantiation (including the members cloned on demand)
    // are not reachable from the source files, so their dependencies are collected here.
    for (auto& instDecl : pkg.genericInstantiatedDecls) {
        MarkUsedNode(instDecl.get(), walkerId);
    }
}

void UsedDeclMarker::PruneUnusedImportedDecls(Package& pkg)
{
    auto isUnused = [](Ptr<Decl> decl) { return !decl->isUsedImports; };
    Utils::EraseIf(pkg.srcImportedNonGenericDecls, isUnused);
    Utils::EraseIf(pkg.inlineFuncDecls, isUnused);
}

void UsedDeclMarker::MarkUsedPackageInFile(Package& pkg)
{
    // Runs from PerformDesugarAfterInstantiation, i.e. inside the generic-instantiation stage.
    Utils::ProfileRecorder recorder("Generic Instantiation", "MarkUsedPackageInFile");
    visitedTys.clear();
    // Later CJMP source sets may use any import. Mark all imports as used so mangling and CHIR
    // retain them without needing to handle the compilation mode themselves.
    if (options.IsCompilingCJMP()) {
        unsigned walkerId = Walker::GetNextWalkerID();
        MarkAllImportedDecls(pkg, walkerId);
        for (auto importPkg : importManager.GetAllImportedPackages()) {
            if (!importPkg || !importPkg->srcPackage) {
                continue;
            }
            MarkAllImportedDecls(*importPkg->srcPackage, walkerId);
        }
        return;
    }
    unsigned walkerId = Walker::GetNextWalkerID();
    MarkImplicitlyUsedDecls(walkerId);
    MarkBuiltinExtends(walkerId);
    MarkSourceFiles(pkg, walkerId);
    MarkInstantiatedDecls(pkg, walkerId);
    // No post-pass expansion of used nominals is needed: an imported nominal becomes used only through
    // MarkUsedDecl, which marks its layout/dispatch members and their dependencies in the same step.
    // Re-walking already-used nominals here would be a no-op, because MarkUsedDecl skips them.
    PruneUnusedImportedDecls(pkg);
}
