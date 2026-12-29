// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file defines functions for looking up symbol.
 */

#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"

#include "cangjie/AST/ScopeManagerApi.h"

#include <unordered_set>

using namespace Cangjie;
using namespace AST;
using namespace TypeCheckUtil;

namespace {
class LookUpImpl {
public:
    LookUpImpl(const ASTContext& ctx, DiagnosticEngine& diag, TypeManager& manger, ImportManager& importManager)
        : ctx(ctx), diag(diag), typeManager(manger), importManager(importManager)
    {
    }

    ~LookUpImpl() = default;

    /**
     * Search target by namespace(like class, interface, struct, enum) and field name.
     * NOTE: decl which has 'IN_REFERENCE_CYCLE' should only be intercepted during checking 'inheritedTypes'.
     */
    std::vector<Ptr<Decl>> FieldLookup(Ptr<Decl> decl, const std::string& fieldName, const LookupInfo& info = {});
    std::vector<Ptr<Decl>> Lookup(const std::string& name, const std::string& scopeName, const Node& node,
        bool onlyLookUpTopLevel = false, bool isSetter = false);
    void FieldLookupExtend(
        DataTy ty, const std::string& fieldName, std::vector<Ptr<Decl>>& results, const LookupInfo& info);

private:
    void AddMemberIfValidForLookup(std::vector<Ptr<Decl>>& results, DataTy baseTy, bool isSetter, Decl& decl);
    /**
     * @brief Determine whether @param decl forms an override or implementation with decl in @param results.
     *        If decl in @param results override the @param decl, do nothing.
     *        If @param decl override the decl in @param results, replace the match item in @param results.
     * @param results the results that have been collected.
     * @param decl currently processed declaration.
     * @param baseTy type of MemberAccess' baseExpr.
     * @param parentTy inherited instantiated types. eg:
     *                 'I1<T1> <: I2<Int64>', parentTy should be 'I2<Int64>'.
     *                 'I1<T1> <: I2<T1>', parentTy should be 'I2<T1>'.
     */
    void ResolveOverrideOrShadow(std::vector<Ptr<Decl>>& results, Decl& decl, Ptr<InterfaceTy> parentTy);
    void FieldLookup(const ClassDecl& cd, const std::string& fieldName, std::vector<Ptr<Decl>>& results,
        const LookupInfo& info);
    void FieldLookup(
        InterfaceTy& idTy, const std::string& fieldName, std::vector<Ptr<Decl>>& results, const LookupInfo& info);
    std::vector<Ptr<Decl>> FieldLookup(const EnumDecl& ed, const std::string& fieldName, const LookupInfo& info);
    std::vector<Ptr<Decl>> FieldLookup(const StructDecl& sd, const std::string& fieldName, const LookupInfo& info);
    std::vector<Ptr<Decl>> FieldLookup(
        const PackageDecl& pd, const std::string& fieldName, Ptr<const File> file);
    std::vector<Ptr<Decl>> StdLibFieldLookup(const Node& node, const std::string& fieldName);
    void ProcessStructDeclBody(
        const std::string& name, const std::string& scopeName, const Node& node, std::vector<Ptr<Decl>>& results);
    bool LookupImpl(const std::string& name, std::string scopeName, const Node& node, bool onlyLookUpTopLevel,
        bool isSetter, std::vector<Ptr<Decl>>& results);
    bool FindRealResult(const Node& node, bool isSetter, std::vector<Ptr<Decl>>& results,
        std::multimap<Position, Ptr<Decl>>& resultsMap, bool isInDeclBody);

    struct InterfaceCandidate {
        Ptr<Decl> decl;
        Ptr<Ty> type;
        bool inheritedDefault{false};
    };
    std::vector<InterfaceCandidate> interfaceCandidates;
    std::unordered_set<const InterfaceTy*> visitedInterfaces;

    // Each ancestor introduces its own formal parameters. Resolve them with the
    // instantiated superclass, including reordered and nested type arguments.
    TypeSubst GetReceiverSubst(DataTy declaredTy, DataTy actualTy)
    {
        auto subst = GenerateTypeMappingByTy(declaredTy, actualTy);
        std::unordered_set<Ptr<Decl>> visited;
        auto current = DynamicCast<ClassTy*>(declaredTy);
        while (current && visited.emplace(current->decl).second) {
            auto parent = current->GetSuperClassTy();
            if (!parent || !parent->decl) {
                break;
            }
            auto concrete = typeManager.GetInstantiatedTy(parent, subst);
            auto mapping = GenerateTypeMappingByTy(parent->decl->DataTy(), concrete);
            subst.insert(mapping.begin(), mapping.end());
            current = parent;
        }
        return subst;
    }

    void MarkInheritedDefaults(DataTy declaredTy, DataTy actualTy)
    {
        if (interfaceCandidates.empty()) {
            return;
        }
        // Compare existing implementations with new interface members using the actual type arguments.
        auto subst = GetReceiverSubst(declaredTy, actualTy);
        for (auto& candidate : interfaceCandidates) {
            if (!candidate.decl || !candidate.decl->IsFuncOrProp() || candidate.decl->TestAttr(Attribute::ABSTRACT)) {
                continue;
            }
            candidate.inheritedDefault = true;
            if (!subst.empty()) {
                candidate.type = typeManager.GetInstantiatedTy(candidate.type, subst);
            }
        }
    }

    bool ResolveCandidateType(size_t i, Ptr<Decl> inResult, Ptr<Decl> newDecl, Ptr<InterfaceTy> parentTy,
        Ptr<Ty>& inResultOuter)
    {
        if (i < interfaceCandidates.size() && interfaceCandidates[i].decl == inResult) {
            inResultOuter = interfaceCandidates[i].type;
            // A method with a different number of type parameters remains an overload.
            return interfaceCandidates[i].inheritedDefault &&
                inResult->GetGenericsCount() == newDecl->GetGenericsCount();
        }
        if (inResult->outerDecl->astKind == ASTKind::EXTEND_DECL &&
            !typeManager.IsSubtype(inResultOuter, parentTy)) {
            // If the decl in results is from extend, we need to check whether the outer type of decl in results
            // is subtype of parentTy. If not, we need to get the instantiated type of the outer type of decl in
            // results.
            auto extendTy = inResult->outerDecl->DataTy();
            auto extendedDecl = Ty::GetDeclPtrOfTy(extendTy);
            if (extendedDecl) {
                auto mappingExtendWithDecl = GenerateTypeMappingByTy(extendTy, extendedDecl->DataTy());
                inResultOuter = typeManager.GetInstantiatedTy(inResultOuter, mappingExtendWithDecl);
            }
        }
        return false;
    }

    void InsertResultsWithInstTy(size_t idx, Ptr<Decl> d, Ptr<InterfaceTy> interfaceTy)
    {
        if (idx >= interfaceCandidates.size()) {
            interfaceCandidates.resize(idx + 1);
        }
        interfaceCandidates[idx] = {d, interfaceTy};
    }
    void SwapResultsWithInstTy(size_t oldIdx, size_t newIdx, Ptr<Decl> d, Ptr<InterfaceTy> interfaceTy)
    {
        if (oldIdx < interfaceCandidates.size()) {
            interfaceCandidates.erase(interfaceCandidates.begin() + static_cast<long>(oldIdx));
        }
        InsertResultsWithInstTy(newIdx, d, interfaceTy);
    }
    bool IsTargetMemberVisibleToNode(const Decl& target, const Node& node);

    const ASTContext& ctx;
    DiagnosticEngine& diag;
    TypeManager& typeManager;
    ImportManager& importManager;
};

bool IgnoredMember(const Decl& decl)
{
    // The cjdb expression calculation may involve calling the A().init() function within a member function.
    if (decl.TestAttr(Attribute::TOOL_ADD)) {
        return false;
    }
    // Constructor, static init, primary ctor and main entry cannot be used by user, just ignore it in field lookup.
    return decl.TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::MAIN_ENTRY) ||
        decl.astKind == ASTKind::PRIMARY_CTOR_DECL;
}

void PreferNonBrokenFunctions(std::vector<Ptr<Decl>>& results)
{
    auto isNonBrokenFunction = [](auto decl) {
        auto function = DynamicCast<FuncDecl*>(decl);
        return function && !function->TestAttr(Attribute::IS_BROKEN);
    };
    // Filter broken functions only if a valid candidate exists; otherwise, keep them to preserve diagnostics.
    if (std::none_of(results.cbegin(), results.cend(), isNonBrokenFunction)) {
        return;
    }
    Utils::EraseIf(results, [](auto decl) {
        auto function = DynamicCast<FuncDecl*>(decl);
        return function && function->TestAttr(Attribute::IS_BROKEN);
    });
}

void UpdatePropOverriddenCache(
    TypeManager& typeManager, const PropDecl& src, std::vector<Ptr<Decl>>& results, Ptr<Ty> baseTy)
{
    for (auto it = results.begin(); it != results.end(); ++it) {
        if (auto fd2 = DynamicCast<PropDecl*>(*it)) {
            IsOverrideOrShadow(typeManager, *fd2, src, baseTy);
        }
    }
}

template <typename T>
inline Ptr<T> GetSpecificDecl(Ptr<Decl> decl)
{
    CJC_ASSERT(decl);
    return StaticCast<T*>(decl->specificImplementation == nullptr ? decl : decl->specificImplementation);
}

// An abstract prop has no accessor body by design, it must still participate in lookup.
inline bool PropHasNoUsableAccessor(const PropDecl& pd, bool isSetter)
{
    if (pd.TestAttr(Attribute::ABSTRACT)) {
        return false;
    }
    return isSetter ? (pd.isVar && pd.setters.empty()) : pd.getters.empty();
}
} // namespace

void LookUpImpl::AddMemberIfValidForLookup(std::vector<Ptr<Decl>>& results, DataTy baseTy, bool isSetter, Decl& decl)
{
    bool covered{false};
    if (auto pd = DynamicCast<PropDecl*>(&decl); pd && PropHasNoUsableAccessor(*pd, isSetter)) {
        return;
    }
    if (decl.astKind != ASTKind::FUNC_DECL) {
        if (auto prop = DynamicCast<PropDecl>(&decl)) {
            UpdatePropOverriddenCache(typeManager, *prop, results, baseTy);
        }
        results.push_back(&decl);
        return;
    }
    for (auto it = results.begin(); it != results.end();) {
        if (auto fd2 = DynamicCast<FuncDecl*>(*it);
            fd2 && IsOverrideOrShadow(typeManager, *fd2, static_cast<FuncDecl&>(decl), baseTy)) {
            // if fd2 is abstract and fd1 is the implementation, then we remove fd2 from results and push
            // fd1 into results
            if (fd2->TestAttr(Attribute::ABSTRACT) && !decl.TestAttr(Attribute::ABSTRACT)) {
                it = results.erase(it);
                results.push_back(&decl);
            }
            covered = true;
            break;
        } else {
            ++it;
        }
    }
    if (!covered) {
        results.push_back(&decl);
    }
}

void LookUpImpl::FieldLookupExtend(
    DataTy ty, const std::string& fieldName, std::vector<Ptr<Decl>>& results, const LookupInfo& info)
{
    CJC_NULLPTR_CHECK(info.file);
    // NOTE: decl which has 'IN_REFERENCE_CYCLE' should only be intercepted during checking 'inheritedTypes'.
    OrderedDeclSet extendFuncs; // Ordered set for diagnostic consistency.
    // always use data type for lookup
    auto extends = typeManager.GetAllExtendsByTy(*ty);
    std::set<Ptr<ExtendDecl>, CmpNodeByPos> orderExtends(extends.begin(), extends.end());
    for (auto& extend : orderExtends) {
        CJC_NULLPTR_CHECK(extend);
        if (!importManager.IsExtendAccessible(*info.file, *extend)) {
            continue;
        }
        for (auto& it : extend->members) {
            if (it->identifier == fieldName) {
                extendFuncs.emplace(it.get());
            }
        }
    }
    // Only defaults already provided by the extended type take precedence. Defaults from
    // distinct extensions must still compete with each other.
    if (!orderExtends.empty() && !interfaceCandidates.empty()) {
        auto receiver = info.baseTy.Ty();
        if (!receiver || Ty::GetDeclPtrOfTy(receiver) != Ty::GetDeclPtrOfTy(ty)) {
            receiver = ty;
        }
        MarkInheritedDefaults(ty, receiver);
        ty = receiver;
    }
    results.insert(results.end(), extendFuncs.begin(), extendFuncs.end());
    // For interface functions found in different extend's inherited interfaces, add them to results when:
    // 1. interface function is not shadowed by already found instance functions.
    // 2. interface functions belong to different extends are all needed to be added to the 'results'
    //    since they will not shadow each other in extend. (Collision will be reported later when checking extend)
    for (auto& extend : orderExtends) {
        CJC_NULLPTR_CHECK(extend);
        if (!importManager.IsExtendAccessible(*info.file, *extend)) {
            continue;
        }
        for (auto& it : extend->inheritedTypes) {
            if (it == nullptr) {
                continue;
            }
            auto interfaceDecl = Ty::GetDeclPtrOfTy(it->DataTy());
            if (!interfaceDecl || interfaceDecl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
                continue;
            }
            auto mappingExtendWithDecl = GenerateTypeMappingByTy(extend->DataTy(), ty);
            auto interfaceTy = typeManager.GetInstantiatedTy(it->DataTy(), mappingExtendWithDecl);
            FieldLookup(*StaticCast<InterfaceTy>(interfaceTy), fieldName, results, info);
        }
    }
}

static void RemoveOverriddenAbstractProperties(std::vector<Ptr<Decl>>& results, const Decl& decl)
{
    if (decl.astKind == ASTKind::PROP_DECL && !decl.TestAttr(Attribute::ABSTRACT)) {
        // Only a same-modal prop replaces an abstract candidate; props with different modals are overloads.
        auto declMode = TypeManager::GetThisParamMode(decl);
        Utils::EraseIf(results, [&declMode](auto it) {
            if (!it->TestAttr(Attribute::ABSTRACT)) {
                return false;
            }
            auto pd = DynamicCast<PropDecl*>(it);
            return !pd || TypeManager::GetThisParamMode(*pd) == declMode;
        });
    }
}

void LookUpImpl::ResolveOverrideOrShadow(std::vector<Ptr<Decl>>& results, Decl& decl, Ptr<InterfaceTy> parentTy)
{
    RemoveOverriddenAbstractProperties(results, decl);
    for (size_t i = 0; i < results.size(); ++i) {
        // Caller guarantees 'decl' must be func or prop.
        if (results[i] == nullptr ||
            (results[i]->astKind != ASTKind::FUNC_DECL && results[i]->astKind != ASTKind::PROP_DECL)) {
            continue;
        }
        auto newDecl = RawStaticCast<Decl*>(&decl);
        auto newDeclMode = TypeManager::HasThisParam(*newDecl) ? TypeManager::GetThisParamMode(*newDecl) : ModalInfo{};
        auto inResult = RawStaticCast<Decl*>(results[i]);
        auto inResMode = TypeManager::HasThisParam(*inResult) ? TypeManager::GetThisParamMode(*inResult) : ModalInfo{};
        Ptr<Ty> inResultOuter = inResult->outerDecl->DataTy();
        // A second path to the same default must preserve its priority.
        bool inheritedDefault = ResolveCandidateType(i, inResult, newDecl, parentTy, inResultOuter);
        if (inheritedDefault && inResult == newDecl && inResultOuter == parentTy) {
            return;
        }
        if (!typeManager.PairIsOverrideOrImpl(*inResult, *newDecl, inResultOuter, inResMode, parentTy, newDeclMode) &&
            !typeManager.PairIsOverrideOrImpl(*newDecl, *inResult, parentTy, newDeclMode, inResultOuter, inResMode)) {
            continue;
        }
        if (typeManager.IsSubtype(parentTy, inResultOuter) ||
            (inResult->TestAttr(Attribute::ABSTRACT) && !newDecl->TestAttr(Attribute::ABSTRACT))) {
            // If newDecl override or shadow the inResult, only reserved decl1.
            results.erase(results.begin() + static_cast<long>(i));
            SwapResultsWithInstTy(i, results.size(), &decl, parentTy);
            results.emplace_back(&decl);
        } else if (inheritedDefault || typeManager.IsSubtype(inResultOuter, parentTy) ||
            (newDecl->TestAttr(Attribute::ABSTRACT) && !inResult->TestAttr(Attribute::ABSTRACT))) {
            // Do nothing. Reserved inResult.
        } else {
            // If the relationship is not override or shadow, both are saved.
            continue;
        }
        // Otherwise, do not insert current candidate into 'results'.
        return;
    }
    InsertResultsWithInstTy(results.size(), &decl, parentTy);
    results.emplace_back(&decl);
}

void LookUpImpl::FieldLookup(
    const ClassDecl& cd, const std::string& fieldName, std::vector<Ptr<Decl>>& results, const LookupInfo& info)
{
    // NOTE: decl which has 'IN_REFERENCE_CYCLE' should only be intercepted during checking 'inheritedTypes'.
    if (!cd.body) {
        return;
    }
    std::vector<Ptr<Decl>> decls;
    for (auto& it : cd.body->decls) {
        if (!it || IgnoredMember(*it)) {
            continue;
        }
        decls.push_back(it.get());
    }

    for (auto& decl : decls) {
        auto notValid = decl == nullptr || decl->identifier != fieldName;
        if (notValid) {
            continue;
        }
        auto staticAndNotClassLike = !decl->IsClassLikeDecl() && decl->TestAttr(Attribute::STATIC);
        auto foundTy = info.baseTy;
        if (staticAndNotClassLike) {
            auto genericTy = foundTy ? Ty::GetGenericTyOfInsTy(*foundTy) : nullptr;
            if (genericTy) {
                foundTy = genericTy;
            }
        }
        AddMemberIfValidForLookup(results, TypeManager::GetNonNullTy(foundTy).Ty(), info.isSetter, *decl);
    }
    if (!info.lookupInherit) {
        return;
    }
    // Lookup field in super class and its extend or super interfaces.
    for (auto& it : cd.inheritedTypes) {
        auto super = it ? Ty::GetDeclPtrOfTy(it->GetTy()) : nullptr;
        if (!super || super->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
            continue;
        }
        if (auto superClass = DynamicCast<ClassDecl*>(super)) {
            auto superInfo = info;
            superInfo.lookupExtend = true;
            FieldLookup(*superClass, fieldName, results, superInfo);
        } else if (Is<InterfaceDecl*>(super)) {
            FieldLookup(*StaticCast<InterfaceTy>(it->DataTy()), fieldName, results, {info.baseTy});
        }
    }
    if (info.lookupExtend) {
        FieldLookupExtend(cd.DataTy(), fieldName, results, info);
    }
}

void LookUpImpl::FieldLookup(
    InterfaceTy& idTy, const std::string& fieldName, std::vector<Ptr<Decl>>& results, const LookupInfo& info)
{
    // Search a shared ancestor once per lookup, keeping distinct generic instantiations separate.
    if (!visitedInterfaces.insert(&idTy).second) {
        return;
    }
    auto dataTy = StaticCast<InterfaceTy>(&idTy);
    auto id = GetSpecificDecl<InterfaceDecl>(dataTy->decl);
    // NOTE: decl which has 'IN_REFERENCE_CYCLE' should only be intercepted during checking 'inheritedTypes'.
    if (!id->body) {
        return;
    }
    for (auto& decl : id->body->decls) {
        if (decl == nullptr || decl->identifier != fieldName) {
            continue;
        }
        // static member can also be inherited
        auto foundTy = info.baseTy;
        if (!decl->IsClassLikeDecl() && decl.get()->TestAttr(Attribute::STATIC)) {
            auto genericTy = foundTy ? Ty::GetGenericTyOfInsTy(*foundTy) : nullptr;
            if (genericTy) {
                foundTy = genericTy;
            }
        }
        if (decl->IsFuncOrProp()) {
            ResolveOverrideOrShadow(results, *decl, &idTy);
        } else {
            InsertResultsWithInstTy(results.size(), decl.get(), &idTy);
            results.emplace_back(decl.get());
        }
    }
    if (!info.lookupInherit) {
        return;
    }
    // Lookup field in super interfaces.
    for (auto& it : id->inheritedTypes) {
        if (!it) {
            continue;
        }
        if (auto interfaceTy = DynamicCast<InterfaceTy>(it->DataTy());
            interfaceTy && interfaceTy->decl && !interfaceTy->decl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
            auto promTys = Promotion(typeManager).Promote(&idTy, it->DataTy());
            for (auto promTy : promTys) {
                FieldLookup(*StaticCast<InterfaceTy>(promTy), fieldName, results, {info.baseTy});
            }
        }
    }
}

std::vector<Ptr<Decl>> LookUpImpl::FieldLookup(const EnumDecl& ed, const std::string& fieldName, const LookupInfo& info)
{
    // NOTE: decl which has 'IN_REFERENCE_CYCLE' should only be intercepted during checking 'inheritedTypes'.
    std::vector<Ptr<Decl>> results;
    for (auto& ctor : ed.constructors) {
        if (ctor->identifier == fieldName) {
            results.push_back(ctor.get());
        }
    }
    for (auto& func : ed.members) {
        if (func->identifier == fieldName) {
            results.push_back(func.get());
        }
    }
    for (auto& it : ed.inheritedTypes) {
        if (auto interfaceTy = DynamicCast<InterfaceTy>(it->DataTy());
            interfaceTy && interfaceTy->decl && !interfaceTy->decl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
            FieldLookup(*interfaceTy, fieldName, results, info);
        }
    }
    if (info.lookupExtend) {
        FieldLookupExtend(ed.DataTy(), fieldName, results, info);
    }
    return results;
}

std::vector<Ptr<Decl>> LookUpImpl::FieldLookup(
    const StructDecl& sd, const std::string& fieldName, const LookupInfo& info)
{
    // NOTE: decl which has 'IN_REFERENCE_CYCLE' should only be intercepted during checking 'inheritedTypes'.
    std::vector<Ptr<Decl>> results;
    auto bodySetter = [&fieldName, &results](auto& decl) {
        if (decl != nullptr && decl->identifier == fieldName && !IgnoredMember(*decl)) {
            results.push_back(decl.get());
        }
    };
    auto inheritedTypesSetter = [&fieldName, &results, &info, this](auto& it) {
        if (it == nullptr) {
            return;
        }
        if (auto interfaceTy = DynamicCast<InterfaceTy>(it->DataTy());
            interfaceTy && interfaceTy->decl && !interfaceTy->decl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
            FieldLookup(*interfaceTy, fieldName, results, info);
        }
    };
    std::for_each(sd.body->decls.begin(), sd.body->decls.end(), bodySetter);
    std::for_each(sd.inheritedTypes.begin(), sd.inheritedTypes.end(), inheritedTypesSetter);
    if (info.lookupExtend) {
        FieldLookupExtend(sd.DataTy(), fieldName, results, info);
    }
    return results;
}

std::vector<Ptr<Decl>> LookUpImpl::FieldLookup(
    const PackageDecl& pd, const std::string& fieldName, Ptr<const File> file)
{
    // Must be imported package decl, decls in source package cannot be accessed by package name.
    CJC_ASSERT(pd.TestAttr(Attribute::IMPORTED));
    auto decls = importManager.GetPackageMembersByName(*pd.srcPackage, fieldName, file);
    // Main entry cannot be referenced.
    Utils::EraseIf(decls, [](auto decl) { return decl->TestAttr(Attribute::MAIN_ENTRY); });
    return Utils::SetToVec<Ptr<Decl>>(decls);
}

std::vector<Ptr<Decl>> LookUpImpl::FieldLookup(Ptr<Decl> decl, const std::string& fieldName, const LookupInfo& info)
{
    std::vector<Ptr<Decl>> results;
    if (!decl) {
        return results;
    }
    interfaceCandidates.clear();
    visitedInterfaces.clear();
    // All method from common type are moved to specific one
    // So looking up method in specific type
    decl = GetSpecificDecl<Decl>(decl);
    if (auto cd = DynamicCast<ClassDecl>(decl)) {
        FieldLookup(*cd, fieldName, results, info);
    } else if (auto id = DynamicCast<InterfaceDecl>(decl); id && Ty::IsTyCorrect(id->GetTy())) {
        CJC_ASSERT(id->TyKind() == TypeKind::TYPE_INTERFACE);
        FieldLookup(*StaticCast<InterfaceTy>(id->DataTy()), fieldName, results, info);
    } else if (auto ed = DynamicCast<EnumDecl>(decl)) {
        results = FieldLookup(*ed, fieldName, info);
    } else if (auto sd = DynamicCast<StructDecl>(decl)) {
        results = FieldLookup(*sd, fieldName, info);
    } else if (auto pd = DynamicCast<PackageDecl>(decl)) {
        results = FieldLookup(*pd, fieldName, info.file);
    } else if (auto bid = DynamicCast<BuiltInDecl>(decl)) {
        for (auto& m : bid->GetMemberDecls()) {
            if (m && m->identifier == fieldName) {
                results.push_back(m.get());
            }
        }
        return results;
    }
    PreferNonBrokenFunctions(results);
    return results;
}

std::vector<Ptr<Decl>> LookUpImpl::StdLibFieldLookup(const Node& node, const std::string& fieldName)
{
    std::vector<Ptr<Decl>> results;
    std::string pkgName;
    if (node.TestAttr(Attribute::IN_CORE)) {
        pkgName = CORE_PACKAGE_NAME;
    } else if (node.TestAttr(Attribute::IN_MACRO)) {
        pkgName = AST_PACKAGE_NAME;
    } else {
        return results;
    }
    // Collect all overloads: GetCoreDecl/GetAstDecl only return one Decl, which drops
    // dual-mode stdlib helpers such as composition(~local) / composition(@local?).
    auto cjo = importManager.GetCjoManager();
    CJC_NULLPTR_CHECK(cjo);
    auto& decls = cjo->GetPackageMembersByName(pkgName, fieldName);
    results.insert(results.end(), decls.begin(), decls.end());
    if (results.empty()) {
        auto& implicits = cjo->GetImplicitPackageMembersByName(pkgName, fieldName);
        results.insert(results.end(), implicits.begin(), implicits.end());
    }
    return results;
}

namespace {
/** Check whether the @p target is defined after @p ref node. */
inline bool IsDefinedAfter(const Decl& target, const Node& ref)
{
    return target.begin > ref.begin;
}

bool IsNodeInVarDecl(const ASTContext& ctx, const Node& node, VarDecl& vd)
{
    bool found = false;
    auto& nodeToSearch = ctx.GetOuterVarDeclAbstract(vd);
    Walker walker(&nodeToSearch, [&node, &found](Ptr<const Node> n) -> VisitAction {
        if (n == &node) {
            found = true;
            return VisitAction::STOP_NOW;
        }
        return VisitAction::WALK_CHILDREN;
    });
    walker.Walk();
    return found;
}

bool IsNodeInDestructed(const Node& node, VarDecl& vd)
{
    if (!vd.parentPattern || !vd.parentPattern->ctxExpr) {
        return false;
    }
    bool found = false;
    Walker walker(vd.parentPattern->ctxExpr, [&node, &found](Ptr<const Node> n) -> VisitAction {
        if (n == &node) {
            found = true;
            return VisitAction::STOP_NOW;
        }
        return VisitAction::WALK_CHILDREN;
    });
    walker.Walk();
    return found;
}

bool IsNodeInTypeAliasDecl(const Node& node, const TypeAliasDecl& tad)
{
    bool found = false;
    Walker walker(tad.type.get(), [&node, &found](Ptr<const Node> n) -> VisitAction {
        if (n == &node) {
            found = true;
            return VisitAction::STOP_NOW;
        }
        return VisitAction::WALK_CHILDREN;
    });
    walker.Walk();
    return found;
}
} // namespace

bool LookUpImpl::IsTargetMemberVisibleToNode(const Decl& target, const Node& node)
{
    // In the LSP, the 'node' may be a new ast node, 'curFile' pointer consistency cannot be ensured.
    if (target.curFile && node.curFile && *target.curFile == *node.curFile) {
        return true;
    }
    Symbol* sym = ScopeManager::GetCurSymbolByKind(SymbolKind::STRUCT, ctx, node.scopeName);
    return IsLegalAccess(sym, target, node, importManager, typeManager);
}

bool LookUpImpl::FindRealResult(const Node& node, bool isSetter, std::vector<Ptr<Decl>>& results,
    std::multimap<Position, Ptr<Decl>>& resultsMap, bool isInDeclBody)
{
    // If previous found targets are not empty and not all function decls, no need to find more from parent scope.
    bool wasAllFunction = !results.empty() && IsAllFuncDecl(results);
    if (!results.empty() && !wasAllFunction) {
        return true;
    }
    for (auto it : std::as_const(resultsMap)) {
        auto targetDecl = it.second;
        // Compiler added init FuncParam, and it's RHS expr of Assignment.
        bool initFuncParam = targetDecl->begin == INVALID_POSITION && node.begin == INVALID_POSITION;
        // Compiler added init LHS expr of Assignment.
        bool initAssignLHS = node.begin == INVALID_POSITION && node.scopeLevel > targetDecl->scopeLevel;
        if (targetDecl->astKind == ASTKind::VAR_DECL) {
            auto vd = RawStaticCast<VarDecl*>(targetDecl);
            initAssignLHS = initAssignLHS || vd->isResourceVar;
        }
        // Toplevel decls, static decls, compiler added init parameter and left expression are not order related.
        bool orderRelated = !initFuncParam && !initAssignLHS && !(targetDecl->scopeLevel == 0 || isInDeclBody);
        if ((orderRelated && IsDefinedAfter(*targetDecl, node)) || IgnoredMember(*targetDecl)) {
            continue; // Ignore target defined after reference node.
        }
        // If found targets in parent scope are all function decls,
        // stop finding other result from current scope when any non-function is found.
        if ((wasAllFunction && !targetDecl->IsFunc())) {
            return true;
        }
        if (targetDecl->astKind == ASTKind::TYPE_ALIAS_DECL) {
            // Should not put the target type alias which the initializer include this node.
            auto tad = RawStaticCast<TypeAliasDecl*>(targetDecl);
            if (IsNodeInTypeAliasDecl(node, *tad)) {
                continue;
            }
        }
        if (!Is<VarDecl>(targetDecl)) {
            results.emplace_back(RawStaticCast<Decl*>(targetDecl));
            continue;
        }
        // Should not put the target varDecl which the initializer include this node.
        auto vd = RawStaticCast<VarDecl*>(targetDecl);
        if (targetDecl->astKind != ASTKind::PROP_DECL &&
            (IsNodeInVarDecl(ctx, node, *vd) || IsNodeInDestructed(node, *vd))) {
            continue;
        }
        if (targetDecl->astKind == ASTKind::PROP_DECL) {
            auto pd = RawStaticCast<PropDecl*>(targetDecl);
            if (PropHasNoUsableAccessor(*pd, isSetter)) {
                continue;
            }
            // Props support modal overloading: collect all same-name candidates and let
            // ResolvePropOverload pick one. Do not apply the single-VarDecl shadow rule here.
            results.emplace_back(vd);
            continue;
        }
        results.emplace_back(vd);
        // If the node is a RefExpr of CallExpr, we should continue to collect all candidate Decls.
        if (auto refExpr = DynamicCast<const RefExpr*>(&node); refExpr && refExpr->callOrPattern) {
            continue;
        }
        // Otherwise, we only collect one VarDecl by shadow rules.
        return true;
    }
    return false;
}

void LookUpImpl::ProcessStructDeclBody(
    const std::string& name, const std::string& scopeName, const Node& node, std::vector<Ptr<Decl>>& results)
{
    // Lookup for inherited members, eg:
    // 1. from subclass body finding any member from parent class
    // 2. from extend body finding any member from the extened type decl.
    auto parentScopeName = ScopeManagerApi::GetParentScopeName(scopeName);
    auto parentSopeGateName = ScopeManagerApi::GetScopeGateName(parentScopeName);
    auto parentScopeGateSym = ScopeManagerApi::GetScopeGate(ctx, parentSopeGateName);
    if (parentScopeGateSym == nullptr) {
        return;
    }
    CJC_NULLPTR_CHECK(node.curFile);
    auto currentDecl = StaticCast<Decl*>(parentScopeGateSym->node);
    LookupInfo info{.baseTy = currentDecl->GetTy(),
        .file = node.curFile,
        .lookupExtend = currentDecl->astKind == ASTKind::EXTEND_DECL};
    auto typeDecl = Ty::GetDeclPtrOfTy(currentDecl->GetTy());
    if (!typeDecl) {
        // Lookup for extend of builtin type.
        FieldLookupExtend(currentDecl->DataTy(), name, results, info);
        return;
    }
    auto fields = FieldLookup(typeDecl, name, info);
    for (auto it : fields) {
        if (auto vd = DynamicCast<VarDecl*>(it);
            vd && it->astKind != ASTKind::PROP_DECL && IsNodeInVarDecl(ctx, node, *vd)) {
            continue;
        } else if (IsTargetMemberVisibleToNode(*it, node)) {
            results.emplace_back(it);
        }
    }
}

bool LookUpImpl::LookupImpl(const std::string& name, std::string scopeName, const Node& node, bool onlyLookUpTopLevel,
    bool isSetter, std::vector<Ptr<Decl>>& results)
{
    do {
        auto targetDecls = ctx.GetDeclsByName({name, scopeName});
        std::multimap<Position, Ptr<Decl>> resultsMap;
        for (auto decl : targetDecls) {
            CJC_NULLPTR_CHECK(decl);
            if (IsTargetVisibleToNode(*decl, node)) {
                resultsMap.emplace(decl->begin, decl);
            }
        }
        auto scopeGateName = ScopeManagerApi::GetScopeGateName(scopeName);
        auto scopeGateSym = ScopeManagerApi::GetScopeGate(ctx, scopeGateName);
        bool isInDeclBody = scopeGateSym != nullptr && scopeGateSym->node != nullptr &&
            (scopeGateSym->node->IsNominalDeclBody() || scopeGateSym->node->TestAttr(Attribute::IN_EXTEND) ||
                scopeGateSym->node->astKind == ASTKind::ENUM_DECL);
        if (FindRealResult(node, isSetter, results, resultsMap, isInDeclBody)) {
            return true;
        }
        // onlyLookUpTopLevel is a flag to mark that the LookUp is invoked at resolve decls stage of PreCheck, the
        // reference type must be at top-level.
        if (scopeGateSym && scopeGateSym->node && scopeGateSym->node->IsNominalDeclBody() && !onlyLookUpTopLevel) {
            ProcessStructDeclBody(name, scopeName, node, results);
        }
        scopeName = ScopeManagerApi::GetParentScopeName(scopeName);
        if (!results.empty() && Is<VarDecl>(results[0])) {
            // For var, only find the nearest targets.
            return true;
        }
    } while (!scopeName.empty());
    return false;
}

std::vector<Ptr<Decl>> LookUpImpl::Lookup(
    const std::string& name, const std::string& scopeName, const Node& node, bool onlyLookUpTopLevel, bool isSetter)
{
    std::vector<Ptr<Decl>> results = StdLibFieldLookup(node, name);
    if (!results.empty()) {
        return results;
    }
    if (name == INVALID_IDENTIFIER) {
        return results;
    }
    if (scopeName.empty()) {
        diag.Diagnose(node, DiagKind::sema_symbol_not_collected, name);
        return results;
    }
    if (LookupImpl(name, scopeName, node, onlyLookUpTopLevel, isSetter, results)) {
        return results;
    }

    // If the targets is not empty and the target is not function but other decls, no need to search in imported
    // decl collections.
    if (!results.empty() && !IsAllFuncDecl(results)) {
        return results;
    } else {
        // Insert import symbols (already sorted by API).
        auto importDecls = importManager.GetImportedDeclsByName(*node.curFile, name);
        results.insert(results.end(), importDecls.begin(), importDecls.end());
    }

    // Remove duplicate function declarations.
    for (auto it = results.begin(); it != results.end(); ++it) {
        bool self = true;
        for (auto i = it; i != results.end();) {
            if (self) {
                self = false;
            } else if (*it == *i) {
                i = results.erase(i);
                continue;
            }
            ++i;
        }
    }
    return results;
}

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::FieldLookup(
    const ASTContext& ctx, Ptr<Decl> decl, const std::string& fieldName, const LookupInfo& info)
{
    LookUpImpl lookUpImpl(ctx, diag, typeManager, importManager);
    return lookUpImpl.FieldLookup(decl, fieldName, info);
}

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::Lookup(
    const ASTContext& ctx, const std::string& name, const std::string& scopeName, const Node& node, bool isSetter)
{
    LookUpImpl lookUpImpl(ctx, diag, typeManager, importManager);
    return lookUpImpl.Lookup(name, scopeName, node, false, isSetter);
}

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::LookupTopLevel(
    const ASTContext& ctx, const std::string& name, const std::string& scopeName, const Node& node, bool isSetter)
{
    LookUpImpl lookUpImpl(ctx, diag, typeManager, importManager);
    return lookUpImpl.Lookup(name, scopeName, node, true, isSetter);
}

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::ExtendFieldLookup(
    const ASTContext& ctx, const File& file, DataTy ty, const std::string& fieldName)
{
    LookUpImpl lookUpImpl(ctx, diag, typeManager, importManager);
    std::vector<Ptr<Decl>> results = {};
    if (Ty::IsTyCorrect(ty)) {
        LookupInfo info{ty, &file};
        lookUpImpl.FieldLookupExtend(ty, fieldName, results, info);
    }
    PreferNonBrokenFunctions(results);
    return results;
}
