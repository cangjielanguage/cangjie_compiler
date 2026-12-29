// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements how to merge inherited parent member to child member.
 */
#include <tuple>

#include "cangjie/AST/Node.h"
#include "cangjie/AST/Types.h"
#include "cangjie/Sema/TypeManager.h"
#include "TypeCheckUtil.h"
#include "InheritanceChecker/StructInheritanceChecker.h"
#include "InheritanceChecker/MemberSignature.h"

using namespace Cangjie;
using namespace AST;
using namespace TypeCheckUtil;

namespace {
/// Add the parent's recorded conflicts and the newly detected types to member.inconsistentTypes.
/// Preserve existing entries and discard duplicates.
void UpdateInconsistentTypes(
    MemberSignature& member, const MemberSignature& parent, const std::vector<ModalTy>& inconsistentTypes)
{
    member.inconsistentTypes.insert(parent.inconsistentTypes.begin(), parent.inconsistentTypes.end());
    member.inconsistentTypes.insert(inconsistentTypes.begin(), inconsistentTypes.end());
}

/// Return a copy of upperBounds with typeMapping applied to every bound. Preserve the type parameter order
/// and leave the original sets unchanged.
std::vector<std::unordered_set<DataTy>> UpdateUpperBoundsSet(
    TypeManager& tyMgr, const std::vector<std::unordered_set<DataTy>>& upperBounds, const TypeSubst& typeMapping)
{
    if (typeMapping.empty() ||
        std::all_of(upperBounds.begin(), upperBounds.end(), [](auto it) { return it.empty(); })) {
        // If typeMapping is empty or 'upperBounds' is empty or
        // All elements in 'upperBounds' are empty, quick quit.
        return upperBounds;
    }
    std::vector<std::unordered_set<DataTy>> allUpperBounds;
    for (const auto& uppers : std::as_const(upperBounds)) {
        std::unordered_set<DataTy> newUppers;
        for (auto it : uppers) {
            newUppers.emplace(tyMgr.GetInstantiatedTy(it, typeMapping));
        }
        allUpperBounds.emplace_back(newUppers);
    }
    return allUpperBounds;
}

/// When merging distinct generic functions with the same number of type parameters, translate the bounds of other
/// into the type parameters of src and add them to src.upperBounds.
void MergeUpperBounds(TypeManager& tyMgr, MemberSignature& src, const MemberSignature& other)
{
    if (src.decl == other.decl || src.upperBounds.empty() || src.upperBounds.size() != other.upperBounds.size()) {
        return;
    }
    TypeSubst typeMapping = tyMgr.GenerateGenericMappingFromGeneric(
        *RawStaticCast<FuncDecl*>(other.decl), *RawStaticCast<FuncDecl*>(src.decl));
    for (size_t i = 0; i < other.upperBounds.size(); ++i) {
        // An unconstrained declaration (empty bound set) accepts all types. Merging it with a constrained
        // declaration must keep the combined requirement unconstrained instead of tightening it.
        if (src.upperBounds[i].empty() || other.upperBounds[i].empty()) {
            src.upperBounds[i].clear();
            continue;
        }
        for (auto upper : other.upperBounds[i]) {
            src.upperBounds[i].emplace(tyMgr.GetInstantiatedTy(upper, typeMapping));
        }
    }
}

/// Append the types of target and src, in that order, to inconsistentTypes. For function types, record only
/// the return type. The caller decides whether the pair represents a conflict.
void SetPossibleInconsistentType(
    const MemberSignature& target, const MemberSignature& src, std::vector<ModalTy>& inconsistentTypes)
{
    auto getTy = [](const MemberSignature& member) -> ModalTy {
        if (auto ty = DynamicCast<FuncTy>(member.ty)) {
            return ty->retTy;
        }
        return member.ty;
    };
    inconsistentTypes.emplace_back(getTy(target));
    inconsistentTypes.emplace_back(getTy(src));
}

/// Return whether the signatures match and the parent type used for comparison. Native FFI checks need the
/// substituted parent type even when generic functions have different parameter types.
std::pair<bool, DataTy> MatchInheritedFunction(
    TypeManager& tyMgr, const MemberSignature& parent, const MemberSignature& child)
{
    if (parent.thisMode != child.thisMode ||
        parent.decl->TestAttr(Attribute::STATIC) != child.decl->TestAttr(Attribute::STATIC) ||
        parent.decl->TestAttr(Attribute::GENERIC) != child.decl->TestAttr(Attribute::GENERIC)) {
        return {false, parent.ty};
    }
    auto parentTy = parent.ty;
    if (parent.decl->TestAttr(Attribute::GENERIC)) {
        auto mapping = tyMgr.GenerateGenericMappingFromGeneric(*parent.decl, *child.decl);
        parentTy = tyMgr.GetInstantiatedTy(parentTy, mapping);
    }
    const auto& parentFunc = StaticCast<FuncTy>(*parentTy);
    const auto& childFunc = StaticCast<FuncTy>(*child.ty);
    return {tyMgr.IsFuncParameterTypesIdentical(parentFunc, childFunc), parentTy};
}

/// A derived interface redeclaring an inherited function is checked against its base directly.
bool HasConflictingInterfaceMutModifier(
    TypeManager& tyMgr, const MemberSignature& parent, const MemberSignature& child)
{
    if (!parent.decl->IsFunc() || !child.decl->IsFunc() ||
        parent.decl->TestAttr(Attribute::MUT) == child.decl->TestAttr(Attribute::MUT)) {
        return false;
    }
    auto parentInterface = DynamicCast<const InterfaceDecl*>(parent.decl->outerDecl);
    auto childInterface = DynamicCast<const InterfaceDecl*>(child.decl->outerDecl);
    if (!parentInterface || !childInterface) {
        return false;
    }
    auto inheritsInterface = [&tyMgr](const InterfaceDecl& sub, const InterfaceDecl& sup) {
        auto superTys = tyMgr.GetAllSuperInterfaceTysBFS(sub);
        return std::any_of(superTys.begin(), superTys.end(),
            [&sup](auto& ty) { return ty->declPtr.get() == &sup || ty->decl.get() == &sup; });
    };
    return parentInterface != childInterface && !inheritsInterface(*parentInterface, *childInterface) &&
        !inheritsInterface(*childInterface, *parentInterface);
}

void MergeInterfaceMutRequirements(TypeManager& tyMgr, MemberSignature& result,
    const MemberSignature& parent, const MemberSignature& child)
{
    if (!parent.decl->IsFunc()) {
        return;
    }
    if (HasConflictingInterfaceMutModifier(tyMgr, parent, child)) {
        result.conflictingMutFunc = result.decl == parent.decl ? child.decl : parent.decl;
    } else if (!result.conflictingMutFunc) {
        result.conflictingMutFunc = parent.conflictingMutFunc ? parent.conflictingMutFunc : child.conflictingMutFunc;
    }
}

/// Check that candidate accepts all generic arguments and const calls allowed by required.
bool SatisfiesFunctionConstraints(TypeManager& tyMgr, const MemberSignature& required, const MemberSignature& candidate)
{
    if (required.decl->IsConst() && !candidate.decl->IsConst()) {
        return false;
    }
    if (required.upperBounds.size() != candidate.upperBounds.size()) {
        return false;
    }
    if (candidate.upperBounds.empty()) {
        return true;
    }
    auto mapping = tyMgr.GenerateGenericMappingFromGeneric(*required.decl, *candidate.decl);
    auto requiredBounds = UpdateUpperBoundsSet(tyMgr, required.upperBounds, mapping);
    for (size_t i = 0; i < candidate.upperBounds.size(); ++i) {
        auto candidateBounds = candidate.upperBounds[i];
        candidateBounds.erase(tyMgr.GetAnyTy());
        if (!AreChildBoundsLooser(requiredBounds[i], candidateBounds, tyMgr)) {
            return false;
        }
    }
    return true;
}

bool ShouldCheckInterfaceConstraints(const MemberSignature& parent, const MemberSignature& child, bool inherited)
{
    return Is<InterfaceDecl>(parent.decl->outerDecl) && Is<InterfaceDecl>(child.decl->outerDecl) &&
        (inherited || parent.decl->TestAttr(Attribute::ABSTRACT) || child.decl->TestAttr(Attribute::ABSTRACT));
}

bool CarriesDefault(const MemberSignature& member)
{
    return member.hasInheritedDefault || member.decl->TestAttr(Attribute::DEFAULT);
}

/// Complete the merge after the caller selects the declaration and type in result. Mark result as a replacement,
/// merge generic bounds, retain the property with opposite mutability on conflict, and update the extension origin
/// and interface status.
void MergeInheritedMember(TypeManager& tyMgr, MemberSignature& result, const MemberSignature& parent,
    const MemberSignature& child, bool inheritedInterfaces, bool mergeBounds)
{
    // Interface properties supplied by separate extensions compete as implementations of the same requirement.
    bool extensionInterfaces = parent.extendDecl && child.extendDecl && Is<InterfaceDecl>(parent.decl->outerDecl) &&
        Is<InterfaceDecl>(child.decl->outerDecl);
    if (Is<PropDecl>(parent.decl) && (inheritedInterfaces || extensionInterfaces)) {
        auto first = StaticCast<PropDecl>(parent.decl);
        auto second = StaticCast<PropDecl>(child.decl);
        result.conflictingProp = parent.conflictingProp;
        if (first->isVar != second->isVar) {
            result.conflictingProp = result.decl == first ? second : first;
        }
    }
    result.hasInheritedDefault = inheritedInterfaces && (CarriesDefault(parent) || CarriesDefault(child));
    if (inheritedInterfaces) {
        MergeInterfaceMutRequirements(tyMgr, result, parent, child);
    }
    result.replaceOther = true;
    if (inheritedInterfaces && parent.decl->IsFunc() && mergeBounds) {
        MergeUpperBounds(tyMgr, result, result.decl == parent.decl ? child : parent);
    }
    if (!parent.extendDecl || !child.extendDecl) {
        result.extendDecl = nullptr;
    }
    result.isInheritedInterface = child.isInheritedInterface && inheritedInterfaces;
}
} // namespace

/// Two defaults inherited together or supplied by unrelated extensions leave no unique implementation.
/// The inheriting type must provide its own implementation to resolve the conflict.
bool StructInheritanceChecker::RequiresExplicitImplementation(
    const MemberSignature& parent, const MemberSignature& child, bool isInheritedInterface) const
{
    // Either inherited signature may hide a default behind a stricter abstract requirement.
    if (isInheritedInterface) {
        return parent.shouldBeImplemented || child.shouldBeImplemented ||
            (CarriesDefault(parent) && CarriesDefault(child));
    }
    if (child.decl->TestAttr(Attribute::ABSTRACT)) {
        return parent.shouldBeImplemented;
    }
    if (!CarriesDefault(parent) || !child.decl->TestAttr(Attribute::DEFAULT) || checkingDecls.empty() ||
        !child.extendDecl) {
        return false;
    }
    // A derived class can trigger this check recursively. Compare the extension being checked.
    auto current = DynamicCast<ExtendDecl>(checkingDecls.back());
    return current && !typeManager.IsExtendInheritRelation(*current, *child.extendDecl).first;
}

/// Compare return types of matching functions. For inherited interfaces, keep the parent's type in updated
/// if its return type is compatible with the child's. Record both return types on conflict.
bool StructInheritanceChecker::ComputeInconsistentTypes(const MemberSignature& child, const MemberSignature& parent,
    MemberSignature& updated, bool inheritedInterfaces, std::vector<ModalTy>& inconsistentTypes) const
{
    const auto& parentTy = StaticCast<FuncTy>(*parent.ty);
    const auto& childTy = StaticCast<FuncTy>(*child.ty);
    bool parentAbstract = parent.decl->TestAttr(Attribute::ABSTRACT);
    bool childAbstract = child.decl->TestAttr(Attribute::ABSTRACT);
    bool isValidOverride = parentAbstract || !childAbstract;
    bool consistent = isValidOverride && AreReturnTypesCompatible(parentTy, childTy);
    bool bothInterfaceMembers = inheritedInterfaces && child.decl->outerDecl->astKind == ASTKind::INTERFACE_DECL &&
        parent.decl->outerDecl->astKind == ASTKind::INTERFACE_DECL;
    // An abstract declaration cannot narrow the return type of a default implementation.
    if (bothInterfaceMembers && (!parentAbstract || childAbstract) && AreReturnTypesCompatible(childTy, parentTy)) {
        updated.ty = parent.ty;
        return true;
    }
    if (!consistent) {
        SetPossibleInconsistentType(parent, child, inconsistentTypes);
    }
    return consistent;
}

/// Append both property types with their receiver modes to inconsistentTypes if the modes match and the
/// data types differ. Properties with different receiver modes form separate overloads.
void StructInheritanceChecker::ComputeInconsistentPropTypes(const MemberSignature& child, const MemberSignature& parent,
    std::vector<ModalTy>& inconsistentTypes) const
{
    if (parent.thisMode != child.thisMode) {
        return;
    }
    auto parentTy = parent.ty;
    auto childTy = child.ty;
    if (!Ty::IsTyCorrect(parentTy) || !Ty::IsTyCorrect(childTy)) {
        return;
    }
    if (!typeManager.IsTyEqual(parentTy, childTy)) {
        inconsistentTypes.emplace_back(parent.ty, parent.thisMode);
        inconsistentTypes.emplace_back(child.ty, child.thisMode);
    }
}

bool StructInheritanceChecker::TryMergeInterfaceFunctionConstraints(const MemberSignature& parent,
    const MemberSignature& child, MemberSignature& updated, bool& replaceParent) const
{
    const auto& required = replaceParent ? parent : child;
    const auto& candidate = replaceParent ? child : parent;
    if (SatisfiesFunctionConstraints(typeManager, required, candidate)) {
        return true;
    }
    if (!required.decl->TestAttr(Attribute::ABSTRACT)) {
        return false;
    }

    // Keep the abstract signature when it represents both contracts.
    auto candidateTy = StaticCast<FuncTy>(candidate.ty);
    auto requiredTy = StaticCast<FuncTy>(required.ty);
    if (!AreReturnTypesCompatible(*candidateTy, *requiredTy) ||
        !SatisfiesFunctionConstraints(typeManager, candidate, required)) {
        return false;
    }
    replaceParent = !replaceParent;
    updated = child;
    return true;
}

/// Merge child with matching inherited signatures, retaining unmet requirements for later diagnosis.
void StructInheritanceChecker::UpdateInheritedMemberIfNeeded(
    MemberMap& inheritedMembers, const MemberSignature& child, bool inheritedInterfaces)
{
    bool needImplement = child.decl->outerDecl->astKind == ASTKind::INTERFACE_DECL || inheritedInterfaces;
    auto [begin, end] = inheritedMembers.equal_range(child.decl->identifier);
    auto merged = inheritedMembers.end();
    for (auto it = begin; it != end; ++it) {
        auto parent = it->second;
        if (parent.decl->astKind != child.decl->astKind) {
            continue;
        }
        MemberSignature updated = merged == inheritedMembers.end() ? child : merged->second;
        std::vector<ModalTy> inconsistentTypes;
        bool parentAbstract = parent.decl->TestAttr(Attribute::ABSTRACT);
        bool childAbstract = child.decl->TestAttr(Attribute::ABSTRACT);
        bool replaceParent = parentAbstract || !childAbstract;
        bool shouldUpdate = true;
        bool checkedInterfaceConstraints = false;
        bool inconsistentType = needImplement && (parent.ty != child.ty || parent.thisMode != child.thisMode);
        if (parent.decl->IsFunc()) {
            std::tie(shouldUpdate, parent.ty) = MatchInheritedFunction(typeManager, parent, child);
            if (shouldUpdate) {
                auto consistent = ComputeInconsistentTypes(
                    child, parent, updated, inheritedInterfaces, inconsistentTypes);
                inconsistentType = inconsistentType && !consistent;
                checkedInterfaceConstraints = ShouldCheckInterfaceConstraints(parent, child, inheritedInterfaces);
                shouldUpdate = !checkedInterfaceConstraints ||
                    TryMergeInterfaceFunctionConstraints(parent, child, updated, replaceParent);
            }
        } else if (parent.decl->astKind == ASTKind::PROP_DECL) {
            ComputeInconsistentPropTypes(child, parent, inconsistentTypes);
            shouldUpdate = parent.ty == child.ty && parent.thisMode == child.thisMode;
            if (!inconsistentTypes.empty()) {
                UpdateInconsistentTypes(it->second, parent, inconsistentTypes);
            }
        } else if (inconsistentType) {
            SetPossibleInconsistentType(parent, child, inconsistentTypes);
        }

        CheckNativeFFI(parent, child);
        if (!shouldUpdate) {
            // Retaining separate signatures must not resolve a conflict between inherited defaults.
            if (checkedInterfaceConstraints && RequiresExplicitImplementation(parent, child, inheritedInterfaces)) {
                it->second.shouldBeImplemented = true;
            }
            continue;
        }
        if (replaceParent) {
            it->second = updated;
        }
        if (needImplement && (!parent.inconsistentTypes.empty() || inconsistentType)) {
            UpdateInconsistentTypes(it->second, parent, inconsistentTypes);
        }
        auto& result = it->second;
        MergeInheritedMember(typeManager, result, parent, child, inheritedInterfaces, !checkedInterfaceConstraints);
        result.shouldBeImplemented = RequiresExplicitImplementation(parent, child, result.isInheritedInterface);
        if (!parent.decl->IsFunc() || childAbstract || !replaceParent) {
            return;
        }
        // A concrete implementation can satisfy several retained interface signatures.
        if (merged != inheritedMembers.end()) {
            result.shouldBeImplemented = result.shouldBeImplemented || merged->second.shouldBeImplemented;
            inheritedMembers.erase(merged);
        }
        merged = it;
    }
    if (merged == inheritedMembers.end()) {
        inheritedMembers.emplace(child.decl->identifier, child);
    }
}

/// Instantiate copies of otherMembers for structTy, including their generic bounds, and merge them into members.
/// Mark incoming signatures as inherited interface members when inheritedInterfaces is true. The merge records
/// conflicts for later diagnosis and may report native FFI errors.
void StructInheritanceChecker::MergeInheritedMembers(
    MemberMap& members, const MemberMap& otherMembers, DataTy structTy, bool inheritedInterfaces)
{
    MultiTypeSubst mts;
    typeManager.GenerateGenericMapping(mts, *structTy);
    auto typeMapping = MultiTypeSubstToTypeSubst(mts);
    for (auto& member : otherMembers) {
        auto memberSig = member.second;
        if (inheritedInterfaces) {
            memberSig.isInheritedInterface = true;
        }
        memberSig.ty = typeManager.GetInstantiatedTy(memberSig.ty, typeMapping);
        memberSig.structTy = typeManager.GetInstantiatedTy(memberSig.structTy, typeMapping);
        memberSig.upperBounds = UpdateUpperBoundsSet(typeManager, memberSig.upperBounds, typeMapping);
        UpdateInheritedMemberIfNeeded(members, memberSig, inheritedInterfaces);
    }
}
