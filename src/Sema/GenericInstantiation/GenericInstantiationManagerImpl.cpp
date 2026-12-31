// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * Implements GenericInstantiationManager related methods. Contains:
 * 1. Instantiate all referenced generic decls in non-generic/instantiated decls.
 *    - Copy generic decl and substitute generic types with instantiated types.
 *    - Imported inline functions' content should only be walked if the function is used in source package.
 * 2. Rearrange generic references to instantiated decls.
 *   - Update reference decl pointer from original generic ast to instantiated decl's pointer.
 *     eg: func test<T>(a: T) { // xxx}
 *         var a = test<Int64>
 *         After typecheck, the RefExpr ('test<Int64>')'s member ref.target was pointer to generic version of 'test'.
 *         the rearrange is to update 'refExpr.ref.target' from generic version to instantiated decl created in step 1.
 *    - Update 'typePattern''s compile-time matching status with instantiated types.
 * 3. Some 'Ty' has 'decl' and 'declPtr' members.
 *    We need to update type's corresponding 'decl' memebr to newly instantiated decl.
 *    For cjnative backend, clear imported instantiated decl which has same type with decls instantiate in current
 * package.
 * 4. Remove unused instantiated decls when compiling toy executable with 'O2' option.
 * 5. Validate all used nodes have non-generic sema type in DEBUG version.
 */

#include "GenericInstantiationManagerImpl.h"

#include "BuiltInOperatorUtil.h"
#include "ImplUtils.h"
#include "InstantiatedExtendRecorder.h"
#include "OverrideFunctionResolver.h"
#include "PartialInstantiation.h"
#include "TypeCheckUtil.h"

#include "cangjie/AST/ASTTypeValidator.h"
#include "cangjie/AST/Clone.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/RecoverDesugar.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/AST/Walker.h"
#include "cangjie/Sema/TypeManager.h"
#include "cangjie/Utils/ProfileRecorder.h"

using namespace Cangjie;
using namespace AST;
using namespace TypeCheckUtil;
using GIM = GenericInstantiationManager;

GIM::GenericInstantiationManagerImpl::GenericInstantiationManagerImpl(CompilerInstance& ci)
    : diag(ci.diag),
      importManager(*ci.importManager),
      typeManager(*ci.typeManager),
      testManager(ci.testManager),
      promotion(*ci.typeManager),
      instantiationWalkerID(AST::Walker::GetNextWalkerID()),
      rearrangeWalkerID(AST::Walker::GetNextWalkerID()),
      backend(ci.invocation.globalOptions.backend)
{
    instantiator = [this](auto node) { return CheckNodeInstantiation(*node); };
    rearranger = [this](auto node) { return RearrangeReferencePtr(*node); };
    contextReset = [this](auto node) {
        if (auto decl = DynamicCast<Decl*>(node); decl && !structContext.empty()) {
            // Pop context if current is structure declaration or generic decl inside generic structure declaration.
            if (NeedSwitchContext(*decl) && decl == structContext.back()) {
                structContext.pop_back();
            }
        }
        return VisitAction::WALK_CHILDREN;
    };
    SetOptLevel(ci.invocation.globalOptions);
}

namespace {
class InstantiationGuard {
public:
    InstantiationGuard(std::vector<GenericInfo>& stack, const GenericInfo& info) : stack(stack)
    {
        stack.push_back(info);
    }
    ~InstantiationGuard()
    {
        stack.pop_back();
    }
    InstantiationGuard(const InstantiationGuard&) = delete;
    InstantiationGuard& operator=(const InstantiationGuard&) = delete;

private:
    std::vector<GenericInfo>& stack;
};

void UpdateInstantiatedDeclsLinkage(const Package& pkg)
{
    // All instantiated decls should be marked as internal for cjnative backend.
    // For other backend, only mark extend as internal since extend will be instantiated in used package.
    for (auto& decl : pkg.genericInstantiatedDecls) {
        Walker(decl.get(), [](auto node) {
            if (auto fd = DynamicCast<FuncDecl*>(node); fd) {
                fd->linkage = Linkage::INTERNAL;
            }
            return VisitAction::WALK_CHILDREN;
        }).Walk();
    }
}

inline void UnsetBoxStatus(Package& pkg)
{
    Walker(&pkg, [](auto node) {
        node->DisableAttr(Attribute::NEED_AUTO_BOX);
        return VisitAction::WALK_CHILDREN;
    }).Walk();
}

void ClearUnusedSrcImportedDecls(Package& pkg, const std::function<bool(const Ptr<Decl>&)>& checkUnvisited)
{
    for (auto it = pkg.srcImportedNonGenericDecls.begin(); it != pkg.srcImportedNonGenericDecls.end();) {
        if (checkUnvisited(*it)) {
            // Unset 'SRC_IMPORTED' for unused imported func decls.
            (*it)->DisableAttr(Attribute::SRC_IMPORTED);
            it = pkg.srcImportedNonGenericDecls.erase(it);
        } else {
            ++it;
        }
    }
    Utils::EraseIf(pkg.inlineFuncDecls, checkUnvisited);
}

void ClearInstTysIsNeeded(Node& node)
{
    if (Utils::NotIn(node.astKind, {ASTKind::REF_EXPR, ASTKind::MEMBER_ACCESS, ASTKind::CALL_EXPR})) {
        return;
    }
    if (auto ce = DynamicCast<CallExpr*>(&node); ce && ce->desugarExpr && !ce->desugarExpr->GetTy()->HasGeneric() &&
        Is<NameReferenceExpr*>(ce->baseFunc.get())) {
        StaticCast<NameReferenceExpr*>(ce->baseFunc.get())->instTys.clear();
        return;
    }
    if (auto re = DynamicCast<RefExpr*>(&node)) {
        if (auto target = re->ref.target; target && !target->GetTy()->HasGeneric() &&
            !target->TestAnyAttr(Attribute::INTRINSIC, Attribute::GENERIC)) {
            re->instTys.clear();
            if (target->astKind != ASTKind::TYPE_ALIAS_DECL) {
                re->SetTy(target->GetTy().With(re->TyMode()));
            }
        }
        return;
    }
    if (auto ma = DynamicCast<MemberAccess*>(&node); ma && ma->target && !ma->target->GetTy()->HasGeneric() &&
        !ma->target->TestAnyAttr(Attribute::INTRINSIC, Attribute::GENERIC)) {
        ma->instTys.clear();
        if (ma->target->astKind != ASTKind::TYPE_ALIAS_DECL) {
            ma->SetTy(ma->target->GetTy().With(ma->TyMode()));
        }
    }
}

ModalTy RestoreTypeArguments(ModalTy ty, const TypeSubst& g2gTyMap, TypeManager& typeManager)
{
    auto& raw = *ty;
    std::vector<DataTy> dataTyArgs;
    dataTyArgs.reserve(raw.typeArgs.size());
    for (auto tyArg : raw.typeArgs) {
        dataTyArgs.push_back(GetOriginalTy(tyArg, g2gTyMap, typeManager).Ty());
    }
    if (raw.IsTuple()) {
        auto& tupleTy = StaticCast<TupleTy>(raw);
        return {typeManager.GetTupleTy(dataTyArgs, tupleTy.isClosureTy), ty.Mode()};
    }
    auto decl = Ty::GetDeclPtrOfTy(ty);
    if (!decl) {
        return ty;
    }
    if (raw.IsClass()) {
        auto& classTy = StaticCast<ClassTy&>(raw);
        auto cd = StaticCast<ClassDecl>(decl);
        if (Is<ClassThisTy>(classTy)) {
            return {typeManager.GetClassThisTy(*cd, dataTyArgs), ty.Mode()};
        }
        return {typeManager.GetClassTy(*cd, dataTyArgs), ty.Mode()};
    }
    if (raw.IsInterface()) {
        return {typeManager.GetInterfaceTy(*StaticCast<InterfaceDecl>(decl), dataTyArgs), ty.Mode()};
    }
    if (raw.IsEnum()) {
        return {typeManager.GetEnumTy(*StaticCast<EnumDecl>(decl), dataTyArgs), ty.Mode()};
    }
    if (raw.IsStruct()) {
        return {typeManager.GetStructTy(*StaticCast<StructDecl>(decl), dataTyArgs), ty.Mode()};
    }
    return ty;
}
} // namespace

ModalTy TypeCheckUtil::GetOriginalTy(ModalTy ty, const TypeSubst& g2gTyMap, TypeManager& typeManager)
{
    if (!ty) {
        return ty;
    }
    Ty& raw = *ty;
    if (!raw.IsGeneric() && !raw.HasGeneric()) {
        return ty;
    }
    if (auto gTy = DynamicCast<TyVar>(&raw)) {
        if (auto found = g2gTyMap.find(Ptr<TyVar>(gTy)); found != g2gTyMap.end()) {
            return {found->second};
        }
    }
    if (!raw.IsFunc()) {
        return RestoreTypeArguments(ty, g2gTyMap, typeManager);
    }
    auto& funcTy = StaticCast<FuncTy&>(raw);
    std::vector<ModalTy> paramTys;
    paramTys.reserve(funcTy.paramTys.size());
    for (auto paramTy : funcTy.paramTys) {
        paramTys.emplace_back(GetOriginalTy(paramTy, g2gTyMap, typeManager));
    }
    return {typeManager.GetFunctionTy(paramTys, GetOriginalTy(funcTy.retTy, g2gTyMap, typeManager),
        {funcTy.isC, funcTy.isClosureTy, funcTy.hasVariableLenArg}), ty.Mode()};
}

namespace {
inline bool IsGenericFuncWithDefaultParam(const Decl& decl)
{
    if (auto fd = DynamicCast<FuncDecl>(&decl);
        fd && fd->GetGeneric() && fd->funcBody && !fd->funcBody->paramLists.empty()) {
        for (const auto& param : fd->funcBody->paramLists[0]->params) {
            if (param->desugarDecl) {
                return true;
            }
        }
    }
    return false;
}

void BuildGenericsTyMap(const FuncDecl& fd, TypeSubst& g2gMap)
{
    auto generic = fd.GetGeneric();
    CJC_NULLPTR_CHECK(generic);
    const auto& typeParams = generic->typeParameters;
    for (const auto& param : fd.funcBody->paramLists[0]->params) {
        if (const auto& dd = param->desugarDecl) {
            auto ddGeneric = dd->GetGeneric();
            CJC_ASSERT(ddGeneric && ddGeneric->typeParameters.size() == typeParams.size());
            const auto& ddTypeParams = ddGeneric->typeParameters;
            for (size_t i = 0; i < ddTypeParams.size(); ++i) {
                CJC_ASSERT(ddTypeParams[i]->GetTy().IsCorrect() && typeParams[i]->GetTy().IsCorrect());
                g2gMap.emplace(DynamicCast<TyVar>(ddTypeParams[i]->DataTy()), typeParams[i]->DataTy());
            }
        }
    }
}
} // namespace

void GIM::GenericInstantiationManagerImpl::GenericInstantiatePackage(Package& pkg)
{
    this->curPkg = &pkg;
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "RecordExtend");
    // Collect extend decls by usage.
    RecordExtend(*curPkg);
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "RecordExtend");
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "instantiate");
    if (curPkg->TestAttr(Attribute::INCRE_COMPILE)) {
        InstantiateForIncrementalPackage();
    } else {
        // When `GenericInstantiatePackage` is invoked for multiple times, ensure that global data is clean.
        PartialInstantiation::ResetGlobalMap();
        // Only walk non-generic or instantiated decl's to perform instantiation.
        Walker(curPkg, instantiationWalkerID, instantiator, contextReset).Walk();
    }
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "instantiate");
    AttachContextualMembers();
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "testManager::HandleCreateMock");
    testManager->HandleCreateMock(*curPkg);
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "testManager::HandleCreateMock");
    // Do not perform rearrange, validation and deletion if errors generated.
    if (diag.GetErrorCount() != 0) {
        return;
    }
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "rearrange");
    // Erase un-visited src imported functions during instantiation step.
    ClearUnusedSrcImportedDecls(
        *curPkg, [this](const Ptr<Decl>& it) { return !it->IsConst() && usedSrcImportedDecls.count(it) == 0; });
    // After the instantiation finished and there are instantiatedDecls generated in current package,
    // rearrange the ptr of outer references' target to the instantiated decl.
    // NOTE: Walker will also walk 'genericInstantiatedDecls' in package node.
    Walker(curPkg, rearrangeWalkerID, rearranger, contextReset).Walk();
    RecoverDesugarForBuiltIn();
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "rearrange");
    // Do not perform validation and deletion if errors generated.
    if (diag.GetErrorCount() != 0) {
        return;
    }
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "UpdateInstantiatedExtendMap");
    UpdateInstantiatedExtendMap();
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "UpdateInstantiatedExtendMap");
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "UpdateInstantiatedDeclsLinkage");
    UpdateInstantiatedDeclsLinkage(pkg);
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "UpdateInstantiatedDeclsLinkage");
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "ClearImportedUnusedInstantiatedDecls");
    ClearImportedUnusedInstantiatedDecls();
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "ClearImportedUnusedInstantiatedDecls");
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "ValidateUsedNodes");
    ValidateUsedNodes(diag, pkg);
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "ValidateUsedNodes");
    Utils::ProfileRecorder::Start("GenericInstantiatePackage", "UnsetBoxStatus");
    UnsetBoxStatus(pkg);
    Utils::ProfileRecorder::Stop("GenericInstantiatePackage", "UnsetBoxStatus");
}

void GIM::GenericInstantiationManagerImpl::RecordExtend(AST::Node& node)
{
    InstantiatedExtendRecorder(*this, typeManager)(node);
}

void GIM::GenericInstantiationManagerImpl::InstantiateForIncrementalPackage()
{
    // Instantiate decls which is marked as to be compiled and collect unchanged decls.
    std::vector<Ptr<Decl>> unchanged;
    IterateToplevelDecls(*curPkg, [this, &unchanged](auto& decl) {
        if (decl->TestAttr(Attribute::GENERIC)) {
            return;
        }
        if (decl->toBeCompiled) {
            Walker(decl.get(), instantiationWalkerID, instantiator, contextReset).Walk();
            return;
        }
        unchanged.emplace_back(decl.get());
        if (!decl->IsNominalDecl()) {
            return;
        }
        // Enum constructor is part of whole enum decl, so it will not be separately marked as 'toBeCompiled'.
        // Only need using 'GetMemberDecls' here.
        structContext.push_back(decl.get());
        for (auto& it : decl->GetMemberDecls()) {
            if (it->TestAttr(Attribute::GENERIC)) {
                continue;
            }
            WorkForMembers(*it, [this, &unchanged](auto& member) {
                if (member.toBeCompiled) {
                    Walker(&member, instantiationWalkerID, instantiator, contextReset).Walk();
                } else {
                    unchanged.emplace_back(&member);
                }
            });
        }
        structContext.pop_back();
    });
    // Set 'needCompile' to mark instantiations as not to be compiled,
    // then walk and instantiate toplevel decls for full signature.
    needCompile = false;
    for (auto it : unchanged) {
        if (it->outerDecl) {
            structContext.push_back(it->outerDecl);
            Walker(it, instantiationWalkerID, instantiator, contextReset).Walk();
            structContext.pop_back();
        } else {
            Walker(it, instantiationWalkerID, instantiator, contextReset).Walk();
        }
    }
    needCompile = true;
}

void GIM::GenericInstantiationManagerImpl::UpdateInstantiatedExtendMap()
{
    // Update instantiated extend decl map after instantiation and re-arrange finished.
    for (auto& it : curPkg->genericInstantiatedDecls) {
        if (it->astKind != ASTKind::EXTEND_DECL) {
            continue;
        }
        if (it->GetTy()->IsBuiltin()) {
            typeManager.UpdateBuiltInTyExtendDecl(*it->GetTy(), static_cast<ExtendDecl&>(*it));
        } else if (auto extendedDecl = DynamicCast<InheritableDecl>(Ty::GetDeclOfTy(it->DataTy())); extendedDecl) {
            typeManager.declToExtendMap[extendedDecl].emplace(RawStaticCast<ExtendDecl*>(it.get()));
        }
    }
}

void GIM::GenericInstantiationManagerImpl::ClearImportedUnusedInstantiatedDecls()
{
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
    std::unordered_set<ModalTy> instantiatedTys;
    std::unordered_set<Ptr<Decl>> removedDecls;
    for (auto& decl : curPkg->genericInstantiatedDecls) {
        if (decl->IsNominalDecl()) {
            // Update ty's instantiated decl to make current package's decl as the first choice of type.
            RestoreInstantiatedDeclTy(*decl);
            instantiatedTys.emplace(decl->GetTy());
        }
    }
    // Record erasable decls which have same ty with instantiated decl in current package.
    auto recordEraseNominal = [&removedDecls, &instantiatedTys](auto& it) {
        if (instantiatedTys.find(it->GetTy()) != instantiatedTys.end()) {
            removedDecls.emplace(it.get());
        }
    };
    // Instantiated decls in imported package will not be referenced by any other place.
    // The only 'ty->decl' references are already been replaced in previous step.
    for (const auto& it : importManager.GetAllImportedPackages()) {
        bool ignore = it->srcPackage == this->curPkg || !it->srcPackage->TestAttr(Attribute::IMPORTED);
        if (ignore) {
            continue;
        }
        // Collect and record all erasable decls which have same instantiation types.
        auto importPkg = it->srcPackage;
        std::for_each(
            importPkg->genericInstantiatedDecls.begin(), importPkg->genericInstantiatedDecls.end(), recordEraseNominal);
        // Collect all decls which are inside removed decls.
        std::unordered_set<Ptr<Decl>> removedOtherDecls;
        for (auto& decl : importPkg->genericInstantiatedDecls) {
            Ptr<Decl> outermostDecl = decl->outerDecl;
            while (outermostDecl != nullptr && outermostDecl->outerDecl != nullptr) {
                outermostDecl = outermostDecl->outerDecl;
            }
            if (removedDecls.find(outermostDecl) != removedDecls.end()) {
                removedOtherDecls.emplace(decl.get());
            }
        }
        // Remove corresponding extend type map.
        std::for_each(removedDecls.begin(), removedDecls.end(), [this](auto it) {
            if (it->astKind == ASTKind::EXTEND_DECL) {
                typeManager.RemoveExtendFromMap(*StaticAs<ASTKind::EXTEND_DECL>(it));
            }
        });
        Utils::EraseIf(importPkg->srcImportedNonGenericDecls,
            [&removedDecls](auto it) { return it && removedDecls.find(it->outerDecl) != removedDecls.end(); });
        // Remove all struct decls.
        Utils::EraseIf(importPkg->genericInstantiatedDecls,
            [&removedDecls](auto& it) { return removedDecls.find(it.get()) != removedDecls.end(); });
        // Remove all inner decls.
        Utils::EraseIf(importPkg->genericInstantiatedDecls,
            [&removedOtherDecls](auto& it) { return removedOtherDecls.find(it.get()) != removedOtherDecls.end(); });
        removedDecls.clear(); // Reset collected removed decls for next pacakge.
    }
    // Since the 'ty->decl' may be changed after above process, update extends again.
    UpdateInstantiatedExtendMap();
#endif
}

/**
 * Use Types::Type to establish the map which binds the relationships between the generic parameter type to
 * semantic funcType parameters.
 */
GenericInfo GIM::GenericInstantiationManagerImpl::ConstructGenericInfo(
    Decl& decl, const std::vector<DataTy>& instTys) const
{
    CJC_ASSERT(decl.TestAttr(Attribute::GENERIC));
    TypeSubst gTyToTyMap = GenerateTypeMapping(decl, instTys);
    CJC_ASSERT(!gTyToTyMap.empty());
    GenericInfo genericInfo(&decl, gTyToTyMap);
    return genericInfo;
}

GenericInfo GIM::GenericInstantiationManagerImpl::ConstructGenericInfo(
    Decl& decl, const std::vector<ModalTy>& instTys) const
{
    std::vector<DataTy> typeArgs;
    typeArgs.reserve(instTys.size());
    for (const auto& m : instTys) {
        typeArgs.push_back(m.Ty());
    }
    return ConstructGenericInfo(decl, typeArgs);
}

void GIM::GenericInstantiationManagerImpl::PerformTyInstantiationDuringClone(
    const Node& genericNode, Node& clonedNode, const GenericInfo& info, const TypeSubst& g2gTyMap)
{
    // Instantiate the generic ty to instantiated type.
    if (genericNode.GetTy().IsCorrect()) {
        clonedNode.SetTy(
            typeManager.GetInstantiatedTy(GetOriginalTy(genericNode.GetTy(), g2gTyMap, typeManager), info.gTyToTyMap));
    }
    if (auto ref = DynamicCast<NameReferenceExpr*>(&clonedNode); ref) {
        if (ref->matchedParentTy) {
            ref->matchedParentTy = typeManager.GetInstantiatedTy(
                GetOriginalTy(ref->matchedParentTy, g2gTyMap, typeManager), info.gTyToTyMap);
        }
        for (auto& instTy : ref->instTys) {
            instTy =
                typeManager.GetInstantiatedTy(GetOriginalTy({instTy}, g2gTyMap, typeManager), info.gTyToTyMap).Ty();
        }
    }
}

void GIM::GenericInstantiationManagerImpl::PerformUpdateAttrDuringClone(Node& genericNode, Node& clonedNode) const
{
    auto clonedDecl = As<ASTKind::DECL>(&clonedNode);
    if (clonedDecl == nullptr) {
        return;
    }
    auto genericDecl = RawStaticCast<Decl*>(&genericNode);
    CJC_ASSERT(curPkg != nullptr);
    clonedDecl->moduleName = Utils::GetRootPackageName(curPkg->fullPackageName);
    clonedDecl->fullPackageName = curPkg->fullPackageName;
    clonedDecl->curFile = curPkg->files[0];
    clonedDecl->toBeCompiled = needCompile || genericDecl->toBeCompiled; // Mark for incremental compilation.
    clonedDecl->DisableAttr(Attribute::IMPORTED);
    // The generic static function in instantiated structDecl has attributes GENERIC and GENERIC_INSTANTIATED.
    Ptr<Generic> declGeneric = clonedDecl->GetGeneric();
    if (declGeneric == nullptr) {
        return;
    }
    bool result = false;
    for (auto& typeParameter : declGeneric->typeParameters) {
        result = result || typeParameter->GetTy()->IsGeneric();
    }
    if (result && clonedNode.TestAttr(Attribute::GENERIC)) {
        if (clonedDecl->outerDecl && clonedDecl->outerDecl->IsFunc()) {
            return; // Nested generic function do not record original generic decl.
        }
        clonedNode.EnableAttr(Attribute::GENERIC_INSTANTIATED);
        // This may be accessed by AST2CHIR.
        clonedDecl->genericDecl = genericDecl;
    } else if (!result && clonedNode.TestAttr(Attribute::GENERIC)) {
        clonedNode.DisableAttr(Attribute::GENERIC);
        clonedNode.EnableAttr(Attribute::GENERIC_INSTANTIATED);
    }
}

bool GIM::GenericInstantiationManagerImpl::IsRecursiveInstantiation(const GenericInfo& genericInfo) const
{
    // Borrowed from Sema's infinite instantiation check, see
    // StructInheritanceChecker::WillCauseInfiniteInstantiation.
    if (HaveCyclicSubstitution(typeManager, genericInfo.gTyToTyMap)) {
        return true;
    }
    // A fixed argument such as (Bool, Bool) contains Bool but does not depend on it.
    // Let that specialization enter the cache. Look for repeated strict growth along
    // the active path, allowing intervening calls that permute the parameters.
    for (const auto& [param, argument] : genericInfo.gTyToTyMap) {
        auto larger = argument;
        for (auto it = instantiatingGenericInfos.rbegin(); it != instantiatingGenericInfos.rend(); ++it) {
            if (it->decl != genericInfo.decl) {
                continue;
            }
            auto found = it->gTyToTyMap.find(param);
            if (found == it->gTyToTyMap.end() || !found->second || !larger || larger == found->second ||
                !larger->Contains(found->second)) {
                continue;
            }
            if (larger != argument) {
                return true;
            }
            larger = found->second;
        }
    }
    return false;
}

static void PrepareInstantiatedMembers(Decl& clonedDecl)
{
    // NOTE: Remove primary ctor decl from cloned decl to get stable member index for rearrangement.
    //       This is related to the usage of 'membersIndexMap'.
    auto& members = clonedDecl.GetMemberDecls();
    Utils::EraseIf(members, [](auto& it) { return it->astKind == ASTKind::PRIMARY_CTOR_DECL; });
    for (auto& member : members) {
        member->EnableAttr(Attribute::NO_REFLECT_INFO);
        auto property = DynamicCast<PropDecl*>(member.get());
        if (!property) {
            continue;
        }
        for (auto& getter : property->getters) {
            getter->EnableAttr(Attribute::NO_REFLECT_INFO);
        }
        for (auto& setter : property->setters) {
            setter->EnableAttr(Attribute::NO_REFLECT_INFO);
        }
    }
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::GetInstantiatedDeclWithGenericInfo(const GenericInfo& genericInfo)
{
    auto genericDecl = genericInfo.decl;
    Ptr<Decl> instantiatedDecl = FindInCache(genericInfo);
    // Check if the generic function is already instantiated.
    if (instantiatedDecl) {
        // 'toBeCompiled' need be updated, since unchanged cache also may be created during incremental stage.
        instantiatedDecl->toBeCompiled = instantiatedDecl->toBeCompiled || needCompile;
        return instantiatedDecl;
    }
    if (IsRecursiveInstantiation(genericInfo)) {
        // Recursive instantiation (e.g. `extend<T> Box<T>` referencing `Box<(T, T)>`).
        // Abandon instantiating this declaration and leave the references to be handled at runtime.
        return nullptr;
    }
    TypeSubst g2gTyMap = {};
    if (IsGenericFuncWithDefaultParam(*genericDecl)) {
        BuildGenericsTyMap(*StaticCast<FuncDecl>(genericDecl), g2gTyMap);
    }
    // Clone a generic instantiated funcDecl by changing its generic types to instantiated types.
    // This is a callback function which perform generic type instantiation during the clone period.
    VisitFunc instantiateType = [this, &genericInfo, &g2gTyMap](Node& genericNode, Node& clonedNode) {
        PerformTyInstantiationDuringClone(genericNode, clonedNode, genericInfo, g2gTyMap);
        PerformUpdateAttrDuringClone(genericNode, clonedNode);
    };
    auto clonedDecl = PartialInstantiation::Instantiate<Decl>(genericDecl, instantiateType);
    if (clonedDecl == nullptr) {
        return nullptr;
    }
    if (auto fd = DynamicCast<FuncDecl*>(clonedDecl.get()); fd && fd->funcBody && !fd->funcBody->paramLists.empty()) {
        for (auto& param : std::as_const(fd->funcBody->paramLists[0]->params)) {
            if (param->desugarDecl) {
                param->desugarDecl->DisableAttr(Attribute::GENERIC);
            }
        }
    }
    clonedDecl->EnableAttr(Attribute::GENERIC_INSTANTIATED);
    clonedDecl->EnableAttr(Attribute::NO_REFLECT_INFO);
    clonedDecl->DisableAttr(Attribute::GENERIC, Attribute::IMPORTED);
    PrepareInstantiatedMembers(*clonedDecl);

    instantiatedDecl = clonedDecl.get();
    CJC_ASSERT(curPkg != nullptr);
    (void)curPkg->genericInstantiatedDecls.emplace_back(std::move(clonedDecl));
    instantiatedDecl->genericDecl = genericDecl;
    // Record this instantiated result to maps.
    declInstantiationByTypeMap.emplace(genericInfo, instantiatedDecl);
    instantiatedDeclsMap[genericDecl].insert(instantiatedDecl);

    if (curPkg->TestAttr(Attribute::TOOL_ADD)) {
        return instantiatedDecl; // When the package is create by cjogen, the sub nodes do not need to be walked.
    }
    // Collect extend decls by usage.
    RecordExtend(*instantiatedDecl);
    InstantiationGuard guard(instantiatingGenericInfos, genericInfo);
    Walker(instantiatedDecl, instantiationWalkerID, instantiator, contextReset).Walk();
    return instantiatedDecl;
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::GetInstantiatedDeclWithGenericInfo(
    const GenericInfo& genericInfo, Package& pkg)
{
    curPkg = &pkg;
    auto instantiatedDecl = GetInstantiatedDeclWithGenericInfo(genericInfo);
    if (!instantiatedDecl) {
        return nullptr;
    }
    Walker(instantiatedDecl, rearrangeWalkerID, rearranger, contextReset).Walk();
    return instantiatedDecl;
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::FindInCache(const GenericInfo& info)
{
    auto found = declInstantiationByTypeMap.equal_range(info);
    // Only using instantiated decl in current package.
    // If the first and the second of the range is not equal, it means the target GI can be found in cache.
    for (auto it = found.first; it != found.second; ++it) {
        auto instantiatedDecl = it->second;
        CJC_ASSERT(instantiatedDecl != nullptr);
        if (instantiatedDecl->fullPackageName != curPkg->fullPackageName) {
            continue;
        }
        return instantiatedDecl;
    }
    return nullptr;
}

void GIM::GenericInstantiationManagerImpl::InstantiateGenericDeclWithInstTys(
    Decl& decl, const std::vector<DataTy>& instTys)
{
    // Don't instantiate for type alias decl and builtin decl.
    if (decl.astKind == ASTKind::TYPE_ALIAS_DECL || decl.IsBuiltIn()) {
        return;
    }

    // Target of self call may be rearrange to wrong decl during instantiation. eg:
    // func foo<T> () {
    //     foo<Int32>()
    // }
    auto generalDecl = GetGeneralDecl(decl);
    auto genericTy = GetDeclTy(*generalDecl);
    if (!Ty::IsTyCorrect(genericTy)) {
        InternalError("generic instantiation failed");
        return;
    }

    if (!generalDecl->GetGeneric() || !RequireInstantiation(*generalDecl)) {
        if (!decl.TestAnyAttr(Attribute::IMPORTED, Attribute::GENERATED_TO_MOCK)) {
            return; // If decl is in current package and not mocked, it must be walked by instantiator.
        }
        bool canSkip = curPkg->TestAttr(Attribute::INCRE_COMPILE) && !decl.toBeCompiled && needCompile;
        // If 'canSkip' is true, all decls used by current decl must be unchanged,
        // so the related instantiations does not need be recompiled.
        IncrementalContext changingContext(needCompile, canSkip);
        // If the given decl is not generic decl, checking for following cases:
        // 1. If the 'generalDecl' is existed in 'srcImportedNonGenericDecls', also checking the instantiation for it
        // (including default param function).
        // 2. Otherwise only walk class/interface decls' inherited types.
        if (auto fd = As<ASTKind::FUNC_DECL>(generalDecl); fd && fd->funcBody && !fd->funcBody->paramLists.empty()) {
            for (auto& param : fd->funcBody->paramLists[0]->params) {
                Ptr<Decl> func = param->desugarDecl.get();
                if (func && func->TestAttr(Attribute::SRC_IMPORTED)) {
                    usedSrcImportedDecls.emplace(func);
                    Walker(func, instantiationWalkerID, instantiator, contextReset).Walk();
                }
            }
        }
        // Used imported source decl need to be checked for instantiation
        // since this kind of decl will be re-generated in current package.
        if (generalDecl->TestAttr(Attribute::SRC_IMPORTED)) {
            usedSrcImportedDecls.emplace(generalDecl);
            // Walk inside decl to instantiate all used generics.
            Walker(&decl, instantiationWalkerID, instantiator, contextReset).Walk();
        }
        return;
    }
    // 2. If the type arguments is empty, can not trigger generic instantiation.
    // If type arguments still has generic parameter, need to wait for the instantiation of the generic parameters.
    if (instTys.empty() || Ty::ExistGeneric(instTys)) {
        return;
    }
    // Create struct GenericInfo contains the information of the raw generic function.
    // Do instantiation.
    (void)GetInstantiatedDeclWithGenericInfo(ConstructGenericInfo(*generalDecl, instTys));
}

void GIM::GenericInstantiationManagerImpl::InstantiateGenericDeclWithInstTys(
    Decl& decl, const std::vector<ModalTy>& instTys)
{
    std::vector<DataTy> typeArgs;
    typeArgs.reserve(instTys.size());
    for (const auto& m : instTys) {
        typeArgs.push_back(m.Ty());
    }
    InstantiateGenericDeclWithInstTys(decl, typeArgs);
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::GetGeneralDecl(Decl& decl, bool getOriginal) const
{
    auto target = GetRealTarget(&decl);
    // If decl is toplevel or nested function or haven't been instantiated, directly returns generic decl or itself.
    if (!target->outerDecl || !target->outerDecl->genericDecl || target->outerDecl->IsFunc()) {
        return target->genericDecl ? target->genericDecl : target;
    }
    // If decl is a generic member, return itself.
    if (target->TestAttr(Attribute::GENERIC) && !getOriginal) {
        return target;
    }
    bool isEnumCtor = target->TestAttr(Attribute::ENUM_CONSTRUCTOR);
    // If getOriginal is on, we found original generic version of the target.
    // Else: For generic member, we need use current outerDecl to find generic version of 'target'.
    auto typeDecl = target->outerDecl;
    if ((getOriginal && target->outerDecl->genericDecl) || isEnumCtor || !target->GetGeneric()) {
        typeDecl = target->outerDecl->genericDecl;
    }
    return PartialInstantiation::GetGeneralDecl(decl);
}

bool GIM::GenericInstantiationManagerImpl::ShouldSkipAbstractFuncResolution(DataTy ty, const FuncDecl& fd) const
{
    // Only virtual functions require the search for the actual calling target. If the class where the function's
    // calling target is located is within baseTy itself, the target does not need to be re-assigned.
    if (!fd.outerDecl || !IsVirtualMember(fd)) {
        return true;
    }
    if (ty->IsInterface() && !fd.TestAttr(Attribute::STATIC)) {
        return true;
    }
    return ty->IsClass() && Ty::GetDeclPtrOfTy(fd.outerDecl->GetTy()) == Ty::GetDeclPtrOfTy(ty);
}

Ptr<FuncDecl> GIM::GenericInstantiationManagerImpl::FindFuncInGenericInstantiatedDecl(
    Ty& ty, const FuncDecl& fd, Ptr<FuncDecl> implFunc, const Ptr<Ty>& matchedInstTy) const
{
    auto matchedFunc = implFunc;
    // Get instantiated function or function local on of current impl func.
    for (auto instOuter : GetInstantiatedDecls(*implFunc->outerDecl)) {
        if (!typeManager.IsSubtype(&ty, instOuter->DataTy())) {
            continue;
        }
        WorkForMembersOfDecl(*instOuter, [&fd, &matchedInstTy, &matchedFunc](Decl& d) {
            if (fd.identifier == d.identifier && d.GetTy() == matchedInstTy) {
                matchedFunc = StaticCast<FuncDecl>(&d);
            }
        });
    }
    return matchedFunc;
}

Ptr<FuncDecl> GIM::GenericInstantiationManagerImpl::FindImplFuncForAbstractFunc(
    ModalTy ty, FuncDecl& fd, ModalTy targetBaseTy)
{
    if (ShouldSkipAbstractFuncResolution(ty.Ty(), fd)) {
        return &fd;
    }
    MemberFuncsWithInstTys funcs =
        typeManager.GetOverrideResolver().GetInstMemberFuncWithInstTy(ty.Ty(), fd.identifier);
    // The returned function list is matched only by identifier; functions in 'funcs' are not overrides
    // of each other, only possibly overloads.
    const auto arity = GetGeneralDecl(fd)->GetGenericsCount();
    for (MemberFuncWithInstTys func : funcs) {
        if (!func.first || GetGeneralDecl(*func.first)->GetGenericsCount() != arity) {
            continue;
        }
        bool isInDiffDecl = func.first->outerDecl != GetGeneralDecl(*fd.outerDecl, true);
        // Query the type of the actually overridden version via the semantically resolved target.
        auto matchedInstTy = typeManager.GetOverrideResolver().GetMatchedFuncInstTyByGivenTarget(
            func, fd, targetBaseTy.Ty());
        if (!isInDiffDecl || !Ty::IsTyCorrect(matchedInstTy)) {
            continue;
        }
        // Find the actually instantiated version (if any) via the matched function.
        // There is no need to instantiate the version of the function. Since virtual functions do not undergo
        // instantiation.
        return FindFuncInGenericInstantiatedDecl(*ty, fd, func.first, matchedInstTy);
    }
    return &fd;
}

Ptr<AST::Decl> GIM::GenericInstantiationManagerImpl::ReinstantiatedPartialMemberDecl(
    const GenericInfo& genericInfo, Decl& structDecl, Decl& genericMember, size_t memberIndex)
{
    // Re-instantiate generic member and replace the version stored in 'structDecl'.
    // Since partially instantiated generic member must never be referenced, the replacement is allowed.
    VisitFunc instantiateType = [this, &genericInfo, &structDecl](const Node& genericNode, Node& clonedNode) {
        PerformTyInstantiationDuringClone(genericNode, clonedNode, genericInfo, {});
        if (auto decl = DynamicCast<Decl*>(&clonedNode); decl && decl->outerDecl == genericInfo.decl) {
            decl->outerDecl = &structDecl; // Update outerDecl from generic to instantiated.
        }
    };
    auto clonedDecl = PartialInstantiation::Instantiate<Decl>(&genericMember, instantiateType);
    if (!clonedDecl) {
        InternalError("generic instantiation failed");
        return &genericMember;
    }
    clonedDecl->EnableAttr(Attribute::GENERIC_INSTANTIATED);
    auto partialDecl = clonedDecl.get();
    auto& members = structDecl.GetMemberDecls();
    members[memberIndex] = std::move(clonedDecl);
    return partialDecl;
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::InstantiateMemberInContext(
    const GenericInfo& parentInfo, InheritableDecl& parent, Decl& genericMember)
{
    auto& membersOfParent = contextualMembers[&parent];
    if (auto found = membersOfParent.find(&genericMember); found != membersOfParent.end()) {
        return found->second;
    }
    TypeSubst g2gTyMap = {};
    if (auto fd = DynamicCast<FuncDecl*>(&genericMember); fd && IsGenericFuncWithDefaultParam(*fd)) {
        BuildGenericsTyMap(*fd, g2gTyMap);
    }
    VisitFunc instantiateType = [this, &parentInfo, &parent, &g2gTyMap](Node& genericNode, Node& clonedNode) {
        PerformTyInstantiationDuringClone(genericNode, clonedNode, parentInfo, g2gTyMap);
        PerformUpdateAttrDuringClone(genericNode, clonedNode);
        if (auto decl = DynamicCast<Decl*>(&clonedNode); decl && decl->outerDecl == parentInfo.decl) {
            decl->outerDecl = &parent;
        }
        // Nested bodies also keep back-pointers to the generic parent. The class-body clone fixes them
        // because the parent is cloned in the same pass; cloning a single member has to fix them here.
        if (auto body = DynamicCast<FuncBody*>(&clonedNode); body) {
            if (body->parentClassLike == parentInfo.decl) {
                body->parentClassLike = DynamicCast<ClassLikeDecl*>(&parent);
            }
            if (body->parentStruct == parentInfo.decl) {
                body->parentStruct = DynamicCast<StructDecl*>(&parent);
            }
            if (body->parentEnum == parentInfo.decl) {
                body->parentEnum = DynamicCast<EnumDecl*>(&parent);
            }
        }
    };
    auto clonedDecl = PartialInstantiation::Instantiate<Decl>(&genericMember, instantiateType);
    if (!clonedDecl) {
        return nullptr;
    }
    clonedDecl->genericDecl = &genericMember;
    auto clonedPtr = clonedDecl.get();
    pendingContextualMembers.emplace_back(&parent, std::move(clonedDecl));
    // The clone is owned by its parent nominal. Registering it in instantiatedDeclsMap would make
    // AST2CHIR collect it twice: once as a member of the instantiated nominal and again as a
    // top-level instantiation of the generic member, which translates its body concurrently twice.
    membersOfParent.emplace(&genericMember, clonedPtr);
    // Walking the member on its own does not pass through the instantiated nominal, so install it as
    // the instantiation context: recording used extends and resolving parent types inside the body
    // both read 'structContext'.
    const bool pushContext = structContext.empty() || structContext.back() != &parent;
    if (pushContext) {
        structContext.push_back(&parent);
    }
    // An eagerly cloned member contributes its used extends while its nominal is recorded; a member
    // cloned later has to record them itself, before its body is walked.
    RecordExtend(*clonedPtr);
    // Instantiate the demands inside the new member body right away.
    InstantiationGuard guard(instantiatingGenericInfos, parentInfo);
    Walker(clonedPtr, instantiationWalkerID, instantiator, contextReset).Walk();
    if (pushContext) {
        structContext.pop_back();
    }
    return clonedPtr;
}

void GIM::GenericInstantiationManagerImpl::AttachContextualMembers()
{
    // Appending members while a nominal is being walked would invalidate the walker, so the clones are
    // attached only after the instantiation walk has finished. A clone has to live in its parent's member
    // list: CHIR resolves an instance member's parent custom type from the nominal that owns it.
    for (auto& [parent, clonedDecl] : pendingContextualMembers) {
        parent->GetMemberDecls().emplace_back(std::move(clonedDecl));
    }
    pendingContextualMembers.clear();
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::FindContextualMember(
    Ptr<Decl> structDecl, Ptr<Decl> targetToFind, bool isGetter)
{
    if (!structDecl) {
        return nullptr;
    }
    auto ctx = contextualMembers.find(structDecl);
    if (ctx == contextualMembers.end()) {
        return nullptr;
    }
    auto found = ctx->second.find(targetToFind);
    if (found == ctx->second.end()) {
        return nullptr;
    }
    return GetUsedMemberDecl(*found->second, isGetter);
}

bool GIM::GenericInstantiationManagerImpl::ShouldInstantiateMemberOnDemand(
    const Decl& targetToFind, bool inRearrange, const Decl& structDecl) const
{
    // The member was not cloned eagerly. Create it on demand in the enclosing instantiation context;
    // it is attached to the instantiated parent and rearranged like an eager clone. Only function
    // members are materialized on demand. Static variables/initializers are never cloned into an
    // instantiation: their symbols stay generic so all instantiations share them.
    return !inRearrange && curTriggerNode && curTriggerNode->visitedByWalkerID == instantiationWalkerID &&
        targetToFind.astKind == ASTKind::FUNC_DECL && !IsStaticInitializer(targetToFind) &&
        !targetToFind.TestAttr(Attribute::ENUM_CONSTRUCTOR) && structDecl.IsNominalDecl();
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::FinalizeInstantiatedMember(const GenericInfo& genericInfo,
    Decl& structDecl, Decl& targetToFind, bool isGetter, Ptr<Decl> resultDecl, size_t memberIndex)
{
    CJC_ASSERT(resultDecl);
    // NOTE: If member decl has both 'GENERIC', 'GENERIC_INSTANTIATED' an 'UNREACHABLE' attributes,
    // means current is imported partially instantiated. It needs to be replaced by re-instantiated version.
    if (resultDecl->TestAttr(Attribute::GENERIC, Attribute::GENERIC_INSTANTIATED, Attribute::UNREACHABLE)) {
        // 'membersIndexMap' is built over the generic declaration, so its index does not account for members
        // that were skipped while cloning. Use the position in the instantiated member list instead.
        resultDecl = ReinstantiatedPartialMemberDecl(genericInfo, structDecl, targetToFind, memberIndex);
    }
    return GetUsedMemberDecl(*resultDecl, isGetter);
}

static ModalTy GetPromotedOuterType(Promotion& promotion, ModalTy baseTy, const Decl& outerDecl)
{
    auto declTy = GetDeclTy(outerDecl);
    if (!outerDecl.generic || !outerDecl.TestAttr(Attribute::GENERIC) || !Ty::IsTyCorrect(declTy)) {
        return ModalTy{TypeManager::GetInvalidTy()};
    }
    auto promotedTys = promotion.Promote(baseTy, declTy);
    return promotedTys.empty() ? ModalTy{TypeManager::GetInvalidTy()} : *promotedTys.begin();
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::GetInstantiatedMemberTarget(
    ModalTy baseTy, Decl& target, bool inRearrange)
{
    auto realStructTy = GetPromotedOuterType(promotion, baseTy, *target.outerDecl);
    if (realStructTy->HasInvalidTy() || realStructTy->HasGeneric()) {
        // Shall we really return here if realStructTy->HasGeneric()?
        return &target;
    }
    auto genericInfo = ConstructGenericInfo(*target.outerDecl, typeManager.GetTypeArgs(*realStructTy));
    auto structDecl = FindInCache(genericInfo);
    // If current in instantiation step, instantiate structure declaration if not found.
    if (!structDecl && curTriggerNode && curTriggerNode->visitedByWalkerID == instantiationWalkerID) {
        if (IsRecursiveInstantiation(genericInfo)) {
            // Recursive instantiation: abandon instantiating the structure declaration and let runtime handle it.
            return &target;
        }
        structDecl = GetInstantiatedDeclWithGenericInfo(genericInfo);
    }
    auto [isGetter, targetToFind] = GetRealMemberDecl(target);
    if (auto contextual = FindContextualMember(structDecl, targetToFind, isGetter); contextual) {
        return contextual;
    }
    auto foundIndex = membersIndexMap.find(targetToFind);
    // Function's outerDecl must been instantiated.
    if (!structDecl || foundIndex == membersIndexMap.end()) {
        if (!inRearrange) {
            InternalError("generic instantiation failed");
        }
        return &target;
    }
    auto& members = target.TestAttr(Attribute::ENUM_CONSTRUCTOR) ? RawStaticCast<EnumDecl*>(structDecl)->constructors
                                                                 : structDecl->GetMemberDecls();
    auto tmpTarget = targetToFind.get();
    auto found = std::find_if(members.begin(), members.end(),
        [tmpTarget](auto& member) { return PartialInstantiation::GetGeneralDecl(*member) == tmpTarget; });
    if (found == members.end()) {
        if (ShouldInstantiateMemberOnDemand(*targetToFind, inRearrange, *structDecl) &&
            !IsRecursiveInstantiation(genericInfo)) {
            auto created = InstantiateMemberInContext(
                genericInfo, *StaticCast<InheritableDecl*>(structDecl), *targetToFind);
            if (created) {
                return GetUsedMemberDecl(*created, isGetter);
            }
        }
        return &target;
    }
    auto memberIndex = static_cast<size_t>(std::distance(members.begin(), found));
    return FinalizeInstantiatedMember(
        genericInfo, *structDecl, *targetToFind, isGetter, found->get(), memberIndex);
}

void GIM::GenericInstantiationManagerImpl::GenericMemberAccessInstantiate(MemberAccess& ma)
{
    for (auto& it : ma.typeArguments) {
        Walker walkArg(it.get(), instantiationWalkerID, instantiator, contextReset);
        walkArg.Walk();
    }
    Walker walkBase(ma.baseExpr.get(), instantiationWalkerID, instantiator, contextReset);
    walkBase.Walk();
    auto invalid = !ma.target || !ma.baseExpr || !ma.GetTy().IsCorrect();
    if (invalid || ma.target->astKind == ASTKind::PACKAGE_DECL || TestManager::IsMockAccessor(*ma.target)) {
        return;
    }
    if (auto pd = DynamicCast<PropDecl>(ma.target)) {
        ma.target = GetUsableAccessorForProperty(*pd, !ma.TestAttr(Attribute::LEFT_VALUE));
    }
    auto target = GetRealTarget(ma.target);
    if (target->IsBuiltIn() || !RequireInstantiation(*target)) {
        return;
    }
    auto instTys = ma.instTys;
    // If target is constructor, instantiate outer structure declaration.
    if (IsClassOrEnumConstructor(*target)) {
        target = target->outerDecl;
        CJC_ASSERT(target != nullptr);
        auto baseTy = ma.GetTy()->IsFunc() ? RawStaticCast<FuncTy*>(ma.DataTy())->retTy : ma.GetTy();
        instTys = typeManager.GetTypeArgs(*baseTy);
    }
    // For following conditions, we need to instantiate parent decl first.
    // 1. For function in generic structure declaration. Found partially instantiated decl.
    // 2. For member call of generic decl's member.
    bool needInstantiateParent = target->outerDecl && target->outerDecl->IsNominalDecl() && ma.baseExpr->GetTy() &&
        (IsGenericInGenericStruct(*target) || target->outerDecl->TestAttr(Attribute::GENERIC));
    if (needInstantiateParent) {
        auto baseTy = Ty::IsTyCorrect(ma.matchedParentTy) ? ma.matchedParentTy : ma.baseExpr->GetTy();
        target = GetInstantiatedMemberTarget(baseTy, *target);
    }
    InstantiateGenericDeclWithInstTys(*target, instTys);
    if (!ma.baseExpr->GetTy().IsCorrect()) {
        return;
    }
    if (target->IsFunc() && target->TestAttr(Attribute::GENERIC)) {
        // Also try to instantiate implementation function of generic interface function.
        target =
            FindImplFuncForAbstractFunc(ma.baseExpr->GetTy(), *StaticCast<FuncDecl*>(target), {ma.baseExpr->DataTy()});
        InstantiateGenericDeclWithInstTys(*target, instTys);
    } else if (!IsInDeclWithAttribute(*target, Attribute::GENERIC) && ma.isExposedAccess && target->IsFunc()) {
        // Searching for upper bound call of non-generic access to collect used inline functions earlier.
        target =
            FindImplFuncForAbstractFunc(ma.baseExpr->GetTy(), *StaticCast<FuncDecl*>(target), {ma.baseExpr->DataTy()});
        InstantiateGenericDeclWithInstTys(*target, instTys);
    }
}

void GIM::GenericInstantiationManagerImpl::GenericRefExprInstantiate(RefExpr& re)
{
    for (auto& it : re.typeArguments) {
        Walker walkArg(it.get(), instantiationWalkerID, instantiator, contextReset);
        walkArg.Walk();
    }
    // Generic type decleration do not need to be instantiated.
    if (!re.ref.target || re.ref.target->astKind == ASTKind::PACKAGE_DECL || !re.GetTy().IsCorrect() ||
        re.ref.target->astKind == ASTKind::GENERIC_PARAM_DECL) {
        return;
    }
    if (auto pd = DynamicCast<PropDecl>(re.ref.target)) {
        re.ref.target = GetUsableAccessorForProperty(*pd, !re.TestAttr(Attribute::LEFT_VALUE));
    }
    auto target = GetRealTarget(re.ref.target);
    if (target->IsBuiltIn() || !RequireInstantiation(*target)) {
        return;
    }
    auto instTys = re.instTys;
    // If target is constructor, instantiate outer structure declaration.
    if (IsClassOrEnumConstructor(*target)) {
        target = re.ref.target->outerDecl;
        CJC_ASSERT(target != nullptr);
        auto baseTy = re.GetTy()->IsFunc() ? RawStaticCast<FuncTy*>(re.DataTy())->retTy : re.GetTy();
        instTys = typeManager.GetTypeArgs(*baseTy);
    }
    // For function in generic structure declaration,
    // found decl inside the instantiated outerDecl which is not current context decl.
    bool needInstantiateParent = target->outerDecl && target->outerDecl->IsNominalDecl() &&
        (IsGenericInGenericStruct(*target) || target->outerDecl->TestAttr(Attribute::GENERIC));
    auto structDecl = structContext.empty() ? target->outerDecl : GetStructDeclByContext();
    ModalTy baseTy{};
    if (structDecl != target->outerDecl) {
        baseTy = GetDeclTy(*structDecl);
        CJC_NULLPTR_CHECK(baseTy);
    }
    if (needInstantiateParent && baseTy) {
        target = GetInstantiatedMemberTarget(baseTy, *target);
    }
    InstantiateGenericDeclWithInstTys(*target, instTys);
    if (baseTy && target->IsFunc() && target->TestAttr(Attribute::GENERIC)) {
        // Also try to instantiate implementation function of generic interface function.
        target = FindImplFuncForAbstractFunc(baseTy, *StaticCast<FuncDecl*>(target), baseTy);
        InstantiateGenericDeclWithInstTys(*target, instTys);
    }
}

void GIM::GenericInstantiationManagerImpl::GenericTyExtendInstantiate(ModalTy ty)
{
    if (ty->HasGeneric()) {
        return;
    }
    auto decl = Ty::GetDeclPtrOfTy<InheritableDecl>(ty);
    if (decl) {
        InstantiateGenericDeclWithInstTys(*decl, ty->typeArgs);
    }

    auto extends = typeManager.GetTyUsedExtends(ty.Ty());
    if (extends.empty()) {
        return;
    }
    for (auto it : extends) {
        if (!RequireInstantiation(*it)) {
            continue;
        }
        auto extendTy = GetDeclTy(*it);
        auto promoteRes = promotion.Promote(ty, extendTy);
        CJC_ASSERT(!promoteRes.empty()); // The 'ty' must have promoted result with extended type.
        auto promotedTy = *promoteRes.begin();
        bool ignored = !extendTy || !typeManager.CheckExtendWithConstraint(*ty, it);
        if (ignored) {
            continue;
        }
        InstantiateGenericDeclWithInstTys(*it, typeManager.GetTypeArgs(*promotedTy));
    }
}

void GIM::GenericInstantiationManagerImpl::InstantiateGenericTysForMemoryLayout(ModalTy ty)
{
    if (ty->HasGeneric()) {
        return;
    }
    for (auto it : ty->typeArgs) {
        CJC_NULLPTR_CHECK(it);
        if (!it->typeArgs.empty()) {
            InstantiateGenericTysForMemoryLayout(it);
        }
    }
    auto decl = Ty::GetDeclPtrOfTy<InheritableDecl>(ty);
    if (decl) {
        InstantiateGenericDeclWithInstTys(*decl, ty->typeArgs);
    }
}

void GIM::GenericInstantiationManagerImpl::GenericTypeInstantiate(const Type& type)
{
    // Ignore invalid type node & partially typealias node.
    // If the type contains generic ty, current type node may be typealias substituted node.
    if (!type.GetTy().IsCorrect() || HasIntersectionTy(type.GetTy()) || type.GetTy()->HasGeneric()) {
        return;
    }
    // Instantiated type only by sema type (also for typeAlias substituted cases).
    std::function<void(ModalTy)> instantiateType = [this, &instantiateType](ModalTy ty) {
        for (auto tyArg : ty->typeArgs) {
            instantiateType(tyArg);
        }
        auto target = Ty::GetDeclPtrOfTy(ty);
        if (!target || !RequireInstantiation(*target)) {
            return;
        }
        InstantiateGenericDeclWithInstTys(*target, ty->typeArgs);
    };
    instantiateType(type.GetTy());
}

void GIM::GenericInstantiationManagerImpl::GenericArrayExprInstantiate(const ArrayExpr& ae)
{
    // VArray does not have initFunc and does not need to be instantiated.
    if (ae.GetTy().IsCorrect() && ae.TyKind() != TypeKind::TYPE_ARRAY) {
        return;
    }
    auto arrayTy = RawStaticCast<ArrayTy*>(ae.DataTy());
    if (ae.initFunc != nullptr) {
        auto typeArgs = typeManager.GetTypeArgs(*arrayTy);
        InstantiateGenericDeclWithInstTys(*ae.initFunc, typeArgs);
    }
}

void GIM::GenericInstantiationManagerImpl::GenericArrayLitInstantiate(ArrayLit& al)
{
    for (auto& it : al.children) {
        Walker walkElement(it.get(), instantiationWalkerID, instantiator, contextReset);
        walkElement.Walk();
    }
    auto target = Ty::GetDeclPtrOfTy(al.GetTy());
    if (!target) {
        return;
    }

    InstantiateGenericDeclWithInstTys(*target, al.GetTy()->typeArgs);
}

VisitAction GIM::GenericInstantiationManagerImpl::CheckVisitedNode(Ptr<Node> node, bool checkGeneric)
{
    if (diag.GetErrorCount() != 0) {
        // Error happens, stop walker.
        return VisitAction::STOP_NOW;
    }

    if (!node || (!checkGeneric && node->TestAttr(Attribute::GENERIC))) {
        // We should ignore current node if it:
        // - is invalid,
        // - is generic and we won't check generic.
        return VisitAction::SKIP_CHILDREN;
    }

    if (ignoreKinds.count(node->astKind) > 0) {
        // Current not should be ignored.
        return VisitAction::SKIP_CHILDREN;
    }

    // Ignore compiler added placeholder argument for function's default parameter.
    // NOTE: This should not be translated by CHIR, and never been used.
    if (node->astKind == ASTKind::FUNC_ARG && node->TestAttr(Attribute::HAS_INITIAL)) {
        return VisitAction::SKIP_CHILDREN;
    }

    if (auto decl = DynamicCast<Decl*>(node); decl) {
        if (decl->astKind == ASTKind::CLASS_DECL && decl->identifier.Val().find(BOX_DECL_PREFIX) == 0) {
            // Current decl is a boxed decl, should be skipped.
            return VisitAction::SKIP_CHILDREN;
        }
        // If walk into a structure declaration or generic decl inside generic structure declaration. Update context.
        if (NeedSwitchContext(*decl)) {
            structContext.push_back(decl);
        }
    }

    return VisitAction::WALK_CHILDREN;
}

VisitAction GIM::GenericInstantiationManagerImpl::CheckNodeInstantiation(Node& node)
{
    // Should not walk generated instantiated decls and source imported decls.
    if (auto pkg = DynamicCast<Package*>(&node); pkg) {
        for (auto& it : pkg->files) {
            Walker(it.get(), instantiationWalkerID, instantiator, contextReset).Walk();
        }
        return VisitAction::SKIP_CHILDREN;
    }
    // Validate input node, quit if invalid.
    VisitAction action = CheckVisitedNode(&node);
    if (action != VisitAction::WALK_CHILDREN) {
        return action;
    }

    if (auto expr = DynamicCast<Expr*>(&node); expr && expr->desugarExpr) {
        Walker(expr->desugarExpr.get(), instantiationWalkerID, instantiator, contextReset).Walk();
        return VisitAction::SKIP_CHILDREN;
    }

    curTriggerNode = &node;
    if (node.GetTy().IsCorrect() && !HasIntersectionTy(node.GetTy())) {
        // For memory layout, instantiated all used generics in node's ty.
        InstantiateGenericTysForMemoryLayout(node.GetTy());
        // Extends of type should be instantied by usage.
        GenericTyExtendInstantiate(node.GetTy());
    }
    switch (node.astKind) {
        case ASTKind::REF_EXPR: {
            GenericRefExprInstantiate(*StaticAs<ASTKind::REF_EXPR>(&node));
            return VisitAction::SKIP_CHILDREN;
        }
        case ASTKind::MEMBER_ACCESS: {
            GenericMemberAccessInstantiate(*StaticAs<ASTKind::MEMBER_ACCESS>(&node));
            return VisitAction::SKIP_CHILDREN;
        }
        case ASTKind::REF_TYPE:
        case ASTKind::QUALIFIED_TYPE: {
            GenericTypeInstantiate(*StaticAs<ASTKind::TYPE>(&node));
            return VisitAction::SKIP_CHILDREN;
        }
        case ASTKind::ARRAY_EXPR: {
            GenericArrayExprInstantiate(*StaticAs<ASTKind::ARRAY_EXPR>(&node));
            return VisitAction::WALK_CHILDREN;
        }
        case ASTKind::ARRAY_LIT: {
            GenericArrayLitInstantiate(*StaticAs<ASTKind::ARRAY_LIT>(&node));
            return VisitAction::SKIP_CHILDREN;
        }
        default:
            return VisitAction::WALK_CHILDREN;
    }
}

VisitAction GIM::GenericInstantiationManagerImpl::RearrangeReferencePtr(Node& node)
{
    VisitAction action = CheckVisitedNode(&node, true);
    if (action != VisitAction::WALK_CHILDREN) {
        return action;
    }

    if (auto expr = DynamicCast<Expr*>(&node); expr && expr->desugarExpr) {
        Walker(expr->desugarExpr.get(), rearrangeWalkerID, rearranger, contextReset).Walk();
        ClearInstTysIsNeeded(node);
        return VisitAction::SKIP_CHILDREN;
    }

    curTriggerNode = &node;
    switch (node.astKind) {
        case ASTKind::CALL_EXPR:
            // Rearrange call expr.
            RearrangeCallExprReference(*StaticAs<ASTKind::CALL_EXPR>(&node));
            return VisitAction::WALK_CHILDREN;
        case ASTKind::REF_EXPR:
            // Rearrange ref expr.
            RearrangeRefExprReference(*StaticAs<ASTKind::REF_EXPR>(&node));
            return VisitAction::WALK_CHILDREN;
        case ASTKind::MEMBER_ACCESS:
            RearrangeMemberAccessReference(*StaticAs<ASTKind::MEMBER_ACCESS>(&node));
            return VisitAction::WALK_CHILDREN;
        case ASTKind::REF_TYPE:
        case ASTKind::QUALIFIED_TYPE:
            RearrangeTypeReference(*StaticAs<ASTKind::TYPE>(&node));
            return VisitAction::SKIP_CHILDREN;
        case ASTKind::ARRAY_EXPR:
            RearrangeArrayExprReference(*StaticAs<ASTKind::ARRAY_EXPR>(&node));
            return VisitAction::WALK_CHILDREN;
        case ASTKind::ARRAY_LIT:
            RearrangeArrayLitReference(*StaticAs<ASTKind::ARRAY_LIT>(&node));
            return VisitAction::WALK_CHILDREN;
        case ASTKind::FUNC_BODY:
            RearrangeFuncBodyReference(*StaticAs<ASTKind::FUNC_BODY>(&node));
            return VisitAction::WALK_CHILDREN;
        case ASTKind::TYPE_PATTERN:
        case ASTKind::TUPLE_PATTERN:
        case ASTKind::ENUM_PATTERN:
            UpdateTypePatternMatchResult(*StaticAs<ASTKind::PATTERN>(&node));
            return VisitAction::WALK_CHILDREN;
        default:
            return VisitAction::WALK_CHILDREN;
    }
}

void GIM::GenericInstantiationManagerImpl::RearrangeCallExprReference(CallExpr& ce)
{
    if (!ce.resolvedFunction || !ce.baseFunc || !ce.baseFunc->IsReferenceExpr()) {
        return;
    }
    Walker(ce.baseFunc.get(), rearrangeWalkerID, rearranger, contextReset).Walk();
    Ptr<Decl> target = ce.baseFunc->GetTarget(); // Get re-arranged target.
    // Sema guarantees: base's target not null when 'resolvedFunction' is not null and they are pointing to same decl.
    CJC_NULLPTR_CHECK(target);
    ce.resolvedFunction = StaticCast<FuncDecl*>(target);
    if (target->GetTy()->HasGeneric() || target->GetTy()->IsGeneric()) {
        return;
    }
    ce.SetTy(StaticCast<FuncTy*>(target->DataTy())->retTy.With(ce.TyMode()));
    // Deal for dynamic 'This' binding call.
    // eg: tests/LLT/Sema/class/ThisType/class_generic_dynamic_binding_thistype_ok_2.cj
    if (auto thisTy = DynamicCast<ClassThisTy*>(ce.DataTy());
        thisTy && ce.baseFunc->astKind == ASTKind::MEMBER_ACCESS) {
        ce.SetTy(StaticAs<ASTKind::MEMBER_ACCESS>(ce.baseFunc.get())->baseExpr->GetTy().With(ce.TyMode()));
    }
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::GetInstantiatedTarget(
    ModalTy baseTy, Decl& target, const std::vector<DataTy>& instTys, ModalTy upperTy)
{
    auto genericDecl = GetGeneralDecl(target);
    if (genericDecl->IsBuiltIn()) {
        return &target;
    }

    // Rearrange toplevel decls or nested function decls.
    if (genericDecl->IsNominalDecl() || !genericDecl->outerDecl || !genericDecl->outerDecl->IsNominalDecl()) {
        if (!genericDecl->GetGeneric() || !genericDecl->TestAttr(Attribute::GENERIC)) {
            // Target is not a generic decl.
            return genericDecl;
        }
        Ptr<Decl> instantiatedDecl = FindInCache(ConstructGenericInfo(*genericDecl, instTys));
        // A cloned self-reference may still point at the caller's specialization. On a
        // cache miss retain the generic declaration and the callee's actual type arguments.
        return instantiatedDecl ? instantiatedDecl : genericDecl;
    }
    ModalTy targetBase = Ty::IsTyCorrect(upperTy) && !upperTy->HasGeneric() ? upperTy : baseTy;
    auto decl = GetInstantiatedMemberTarget(targetBase, *genericDecl, true);
    if (decl && decl->TestAttr(Attribute::GENERIC)) {
        auto instDecl = FindInCache(ConstructGenericInfo(*decl, instTys));
        decl = instDecl ? instDecl : decl;
    }
    // Decl may be an interface function which should be rearranged to implementation decl.
    if (decl && decl->IsFunc()) {
        decl = FindImplFuncForAbstractFunc(baseTy, *RawStaticCast<FuncDecl*>(decl), targetBase);
        CJC_NULLPTR_CHECK(decl);
        // Get instantiated version if decl has been updated to implented generic function.
        if (decl->TestAttr(Attribute::GENERIC)) {
            auto instDecl = FindInCache(ConstructGenericInfo(*decl, instTys));
            decl = instDecl ? instDecl : decl;
        }
    }
    if (!decl) {
        return &target;
    }
    return decl;
}

Ptr<Decl> GIM::GenericInstantiationManagerImpl::GetInstantiatedTarget(
    ModalTy baseTy, Decl& target, const std::vector<ModalTy>& instTys, ModalTy upperTy)
{
    std::vector<DataTy> typeArgs;
    typeArgs.reserve(instTys.size());
    for (const auto& m : instTys) {
        typeArgs.push_back(m.Ty());
    }
    return GetInstantiatedTarget(baseTy, target, typeArgs, upperTy);
}

void GIM::GenericInstantiationManagerImpl::RearrangeRefExprReference(RefExpr& re)
{
    // Generic type decleration do not need to be instantiated.
    if (!re.GetTy().IsCorrect() || !re.ref.target || re.ref.target->IsBuiltIn() ||
        re.ref.target->astKind == ASTKind::GENERIC_PARAM_DECL || !RequireInstantiation(*re.ref.target)) {
        return;
    }
    auto baseTy = re.GetTy();
    auto instTys = (re.isThis || re.isSuper) ? typeManager.GetTypeArgs(*re.GetTy()) : re.instTys;
    if (IsClassOrEnumConstructor(*re.ref.target)) {
        baseTy = baseTy->IsFunc() ? RawStaticCast<FuncTy*>(baseTy.Ty())->retTy : baseTy;
        instTys = typeManager.GetTypeArgs(*baseTy);
    } else if (!structContext.empty()) {
        auto structDecl = GetStructDeclByContext();
        // For member used inside owner decl, the base type is type of current structure declaration.
        baseTy = GetDeclTy(*structDecl);
    }
    re.ref.target = GetInstantiatedTarget(baseTy, *re.ref.target, instTys, re.matchedParentTy);
    // If the target of RefExpr has been instantiated, we should clear the field instTys of the latter.
    ClearInstTysIsNeeded(re);
}

void GIM::GenericInstantiationManagerImpl::RearrangeMemberAccessReference(MemberAccess& ma)
{
    Walker(ma.baseExpr.get(), rearrangeWalkerID, rearranger, contextReset).Walk();
    // BaseExpr of member access may be package decl which does no have sema type.
    if (!ma.target || !ma.baseExpr || Ty::IsInitialTy(ma.DataTy()) || ma.target->IsBuiltIn()) {
        return;
    }
    // MemberAccess's base may be package decl which does not have sema type.
    auto baseTy = ma.baseExpr->GetTy().IsCorrect() ? ma.baseExpr->GetTy() : ma.GetTy();
    auto instTys = ma.instTys;
    if (IsClassOrEnumConstructor(*ma.target)) {
        baseTy = baseTy->IsFunc() ? RawStaticCast<FuncTy*>(baseTy.Ty())->retTy : baseTy;
        instTys = typeManager.GetTypeArgs(*baseTy);
    }
    ma.target = GetInstantiatedTarget(baseTy, *ma.target, instTys, ma.matchedParentTy);
    /**
     * For such case:
     * @Java
     * class Sample<T> {
     *     var t: T
     *     init(t: T) { this.t = t }
     * }
     *
     * @Java
     * class A {
     *     var i: Int32
     *     init(i: Int32) { this.i = i }
     * }
     *
     * main() {
     *     var a = A(1)
     *     var s = Sample<A>(a)
     *     println(s.t.i) <============== here
     * }
     * Because `Sample<T>` has been generic erase to `Sample_JObject`, the target of `s.t` is type of `JObject`,
     * but actually it should be `A` here, so we don't update its `ty` to keep it `A`.
     */
    ClearInstTysIsNeeded(ma);
}

void GIM::GenericInstantiationManagerImpl::RearrangeTypeReference(Type& type)
{
    // Ignore invalid type node & partially typealias node.
    // If the type contains generic ty, current type node may be typealias substituted node.
    if (!type.GetTy().IsCorrect() || HasIntersectionTy(type.GetTy()) || type.GetTy()->HasGeneric()) {
        return;
    }
    auto target = Ty::GetDeclPtrOfTy(type.GetTy());
    if (!target) {
        return;
    }
    auto instantiatedDecl = GetInstantiatedTarget(type.GetTy(), *target, type.GetTy()->typeArgs);
    // Type only will be RefType or QualifiedType, guaranteed by caller.
    if (type.astKind == ASTKind::REF_TYPE) {
        auto& rt = static_cast<RefType&>(type);
        rt.ref.target = instantiatedDecl;
    } else {
        auto& qt = static_cast<QualifiedType&>(type);
        qt.target = instantiatedDecl;
    }
}

void GIM::GenericInstantiationManagerImpl::RearrangeArrayExprReference(ArrayExpr& ae)
{
    if (!ae.initFunc || !ae.GetTy().IsCorrect()) {
        return;
    }
    auto decl = FindInCache(ConstructGenericInfo(*ae.initFunc, typeManager.GetTypeArgs(*ae.GetTy())));
    if (!decl) {
        return;
    }
    ae.initFunc = RawStaticCast<FuncDecl*>(decl);
}

void GIM::GenericInstantiationManagerImpl::RearrangeArrayLitReference(ArrayLit& al)
{
    if (al.initFunc && al.GetTy().IsCorrect()) {
        al.initFunc = RawStaticCast<FuncDecl*>(GetInstantiatedTarget(al.GetTy(), *al.initFunc, al.GetTy()->typeArgs));
    }
}

void GIM::GenericInstantiationManagerImpl::RearrangeFuncBodyReference(FuncBody& fb)
{
    if (structContext.empty()) {
        return;
    }

    auto structDecl = GetStructDeclByContext();
    auto baseTy = GetDeclTy(*structDecl);
    if (fb.parentClassLike) {
        fb.parentClassLike =
            RawStaticCast<ClassLikeDecl*>(GetInstantiatedTarget(baseTy, *fb.parentClassLike, baseTy->typeArgs));
    } else if (fb.parentStruct) {
        fb.parentStruct = RawStaticCast<StructDecl*>(GetInstantiatedTarget(baseTy, *fb.parentStruct, baseTy->typeArgs));
    } else if (fb.parentEnum) {
        fb.parentEnum = RawStaticCast<EnumDecl*>(GetInstantiatedTarget(baseTy, *fb.parentEnum, baseTy->typeArgs));
    }
}

void GIM::GenericInstantiationManagerImpl::UpdateTypePatternMatchResult(Pattern& pattern)
{
    if (!pattern.GetTy().IsCorrect()) {
        return;
    }
    // Define the process of updating match result of typePattern.
    auto update = [this](auto targetTy, auto pattern) {
        auto tp = As<ASTKind::TYPE_PATTERN>(pattern);
        if (!tp || tp->matchBeforeRuntime) {
            return;
        }
        // Declaration-based only: the static-only ArkTSType implicit-supertype
        // relation must not turn `case _: ArkTSType` into an always-matching case
        // when instantiation re-adds the runtime-check decision.
        tp->matchBeforeRuntime = typeManager.IsSubtype(targetTy, tp->type->GetTy(), true, false,
            ModalMatchMode::SUBTYPE, false);
        // Only set 'needRuntimeTypeCheck' true if both selector type and pattern type are classlike type.
        tp->needRuntimeTypeCheck = !tp->matchBeforeRuntime && tp->type->GetTy() &&
            IsNeedRuntimeCheck(typeManager, targetTy.Ty(), tp->type->DataTy());
    };
    // Define the process of checking child patterns of current pattern level.
    auto checkChildren = [&update](auto tys, auto& patterns) {
        CJC_ASSERT(tys.size() == patterns.size());
        for (size_t i = 0; i < patterns.size(); ++i) {
            update(tys[i], patterns[i].get());
        }
    };
    // Perform updating for current pattern level. More nesting pattern will be checked during rearrange process later.
    if (auto tuplePattern = DynamicCast<TuplePattern*>(&pattern); tuplePattern) {
        auto tupleTy = DynamicCast<TupleTy>(tuplePattern->DataTy());
        if (tupleTy) {
            checkChildren(tupleTy->typeArgs, tuplePattern->patterns);
        }
    } else if (auto enumPattern = DynamicCast<EnumPattern*>(&pattern); enumPattern) {
        CJC_NULLPTR_CHECK(enumPattern->constructor);
        auto funcTy = DynamicCast<FuncTy>(enumPattern->constructor->DataTy());
        if (funcTy) {
            checkChildren(funcTy->paramTys, enumPattern->patterns);
        }
    } else if (pattern.ctxExpr) {
        update(pattern.ctxExpr->GetTy(), &pattern);
    }
}

/**
 * Remove built-in binary/unary operation's desugar after instantiation and type rearranged.
 * eg: func test<T>(a: T, b: T) where T <: Equatable<T> {
 *         a == b
 *     }
 * 'a == b' will be desugared as call expr after sema check. But if we have 'test<Int64>' then
 * 'a == b' is actually 'Int64' comparing with 'Int64' which can be directly generated as binary expr.
 * so, recover this kind of call expr to original binary/unary expr in this function.
 */
void GIM::GenericInstantiationManagerImpl::RecoverDesugarForBuiltIn() const
{
    for (auto& it : curPkg->genericInstantiatedDecls) {
        // the 'ce' should not be used after recover, so walking in postorder.
        Walker(it.get(), nullptr, [](auto node) {
            auto ce = DynamicCast<CallExpr*>(node);
            bool mayBeBuiltIn = ce && ce->resolvedFunction && ce->resolvedFunction->outerDecl;
            if (!mayBeBuiltIn) {
                return VisitAction::WALK_CHILDREN;
            }
            auto fd = ce->resolvedFunction;
            ModalTy thisTy = fd->outerDecl->GetTy();
            FuncTy* funcTy = DynamicCast<FuncTy>(fd->DataTy());
            if (ce->baseFunc && ce->baseFunc->astKind == ASTKind::MEMBER_ACCESS) {
                thisTy = StaticCast<MemberAccess*>(ce->baseFunc.get())->baseExpr->GetTy();
                CJC_ASSERT(ce->baseFunc->GetTy()->IsFunc());
                funcTy = StaticCast<FuncTy*>(ce->baseFunc->DataTy());
            }
            if (!funcTy || !thisTy) {
                return VisitAction::WALK_CHILDREN;
            }
            // For desugared callExpr in source package we directly recover to original expression.
            // For imported callExpr, we desugar it to binary/unary expression.
            if (funcTy->paramTys.size() == 1 && funcTy->paramTys[0] &&
                TypeCheckUtil::IsBuiltinBinaryExpr(fd->op, *thisTy, *funcTy->paramTys[0])) {
                if (ce->sourceExpr) {
                    if (auto bin = DynamicCast<BinaryExpr>(ce->sourceExpr)) {
                        RecoverToBinaryExpr(*bin);
                    }
                    // otherwise sourceExpr can be a compound assignment expr, e.g. v |= v, where v is of ty Int64, and
                    // | is overloaded operator from an interface that Int64 extends
                } else {
                    auto be = MakeOwnedNode<BinaryExpr>();
                    be->leftExpr = std::move(StaticCast<MemberAccess*>(ce->baseFunc.get())->baseExpr);
                    be->rightExpr = std::move(ce->args[0]->expr);
                    be->op = fd->op;
                    be->SetTy(ce->GetTy());
                    CopyBasicInfo(ce, be.get());
                    AddCurFile(*be, ce->curFile);
                    ce->desugarExpr = std::move(be);
                }
            } else if (funcTy->paramTys.empty() && TypeCheckUtil::IsBuiltinUnaryExpr(fd->op, *thisTy)) {
                if (ce->sourceExpr) {
                    if (auto bin = DynamicCast<UnaryExpr>(ce->sourceExpr)) {
                        RecoverToUnaryExpr(*bin);
                    }
                } else {
                    auto ue = MakeOwnedNode<UnaryExpr>();
                    ue->expr = std::move(StaticCast<MemberAccess*>(ce->baseFunc.get())->baseExpr);
                    ue->op = fd->op;
                    ue->SetTy(ce->GetTy());
                    CopyBasicInfo(ce, ue.get());
                    AddCurFile(*ue, ce->curFile);
                    ce->desugarExpr = std::move(ue);
                }
            }
            return VisitAction::SKIP_CHILDREN;
        }).Walk();
    }
}
