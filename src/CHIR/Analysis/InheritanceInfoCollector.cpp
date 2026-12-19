// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Analysis/InheritanceInfoCollector.h"

#include <array>
#include <unordered_set>

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Utils/Utils.h"

namespace Cangjie::CHIR {
namespace {
enum class TypeScope { PATTERN, QUERY };

struct TypeTerm {
    const Type* type;
    TypeScope scope;
};

using GenericBindings = std::array<std::unordered_map<const GenericType*, TypeTerm>, 2>;

enum class ParentMatch { FULL, DISJOINT, PARTIAL };

TypeTerm ResolveGeneric(TypeTerm current, const GenericBindings& bindings)
{
    while (auto generic = DynamicCast<const GenericType*>(current.type)) {
        const auto& scopeBindings = bindings[static_cast<size_t>(current.scope)];
        auto it = scopeBindings.find(generic);
        if (it == scopeBindings.end()) {
            break;
        }
        current = it->second;
    }
    return current;
}

bool ContainsGeneric(TypeTerm type, const GenericType& generic, TypeScope scope, const GenericBindings& bindings)
{
    auto resolved = ResolveGeneric(type, bindings);
    if (resolved.type == &generic && resolved.scope == scope) {
        return true;
    }
    for (auto arg : resolved.type->GetTypeArgs()) {
        if (ContainsGeneric({arg, resolved.scope}, generic, scope, bindings)) {
            return true;
        }
    }
    return false;
}

bool TypesMayOverlap(TypeTerm lhs, TypeTerm rhs, GenericBindings& bindings)
{
    auto left = ResolveGeneric(lhs, bindings);
    auto right = ResolveGeneric(rhs, bindings);
    if ((left.type == right.type && (left.scope == right.scope || !left.type->IsGenericRelated())) ||
        left.type->IsThis() || right.type->IsThis()) {
        return true;
    }
    if (auto generic = DynamicCast<const GenericType*>(left.type)) {
        if (ContainsGeneric(right, *generic, left.scope, bindings)) {
            return false;
        }
        bindings[static_cast<size_t>(left.scope)].emplace(generic, right);
        return true;
    }
    if (right.type->IsGeneric()) {
        return TypesMayOverlap(right, left, bindings);
    }
    if (left.type->GetTypeKind() != right.type->GetTypeKind()) {
        return false;
    }
    if (auto custom = DynamicCast<const CustomType*>(left.type)) {
        if (custom->GetCustomTypeDef() != StaticCast<const CustomType*>(right.type)->GetCustomTypeDef()) {
            return false;
        }
    }
    if (left.type->IsVArray() &&
        StaticCast<const VArrayType*>(left.type)->GetSize() != StaticCast<const VArrayType*>(right.type)->GetSize()) {
        return false;
    }
    auto leftArgs = left.type->GetTypeArgs();
    auto rightArgs = right.type->GetTypeArgs();
    if (leftArgs.size() != rightArgs.size()) {
        return false;
    }
    for (size_t i = 0; i < leftArgs.size(); ++i) {
        if (!TypesMayOverlap({leftArgs[i], left.scope}, {rightArgs[i], right.scope}, bindings)) {
            return false;
        }
    }
    return true;
}

ParentMatch MatchParent(ClassType& pattern, const ClassType& query,
    CHIRBuilder& builder, std::unordered_map<const GenericType*, Type*>& replaceTable)
{
    auto [matched, mapping] = pattern.CalculateGenericTyMapping(query);
    if (matched && ReplaceRawGenericArgType(pattern, mapping, builder) == &query) {
        replaceTable = std::move(mapping);
        return ParentMatch::FULL;
    }
    // Match variables on both sides, preserving repeated-variable constraints.
    // The same declaration can occur on both sides with independent arguments.
    // Ignore generic bounds here: possible overlaps must remain conservative.
    GenericBindings bindings;
    return TypesMayOverlap({&pattern, TypeScope::PATTERN}, {&query, TypeScope::QUERY}, bindings)
        ? ParentMatch::PARTIAL : ParentMatch::DISJOINT;
}
} // namespace

void InheritanceInfoCollector::Collect(
    ParentTypeMap& parentTypePatterns, DirectSubTypeMap& directSubtypes) const
{
    // Record every parent→child edge visible in this package. Completeness is
    // determined when querying candidates for a particular parent type.
    for (const auto customTypeDef : package->GetAllCustomTypeDef()) {
        auto subType = customTypeDef->GetType();
        for (auto parentTy : customTypeDef->GetSuperTypesInCurDef()) {
            auto parentDef = parentTy->GetClassDef();
            if (IsCoreObject(*parentDef)) {
                continue;
            }
            // Keep the extended type's structure and generic parameters paired
            // with its parent: extend<T> Wrap<Wrap<T>> <: I<T> contributes
            // I<T> -> Wrap<Wrap<T>>, rather than Wrap's unrelated raw type.
            auto [entry, firstParent] = directSubtypes.try_emplace(parentTy);
            if (firstParent) {
                parentTypePatterns[parentDef].emplace_back(parentTy);
            }
            entry->second.emplace_back(subType);
        }
    }
}

std::optional<std::vector<Type*>> InheritanceInfoCollector::CollectCandidates(ClassType& parentType,
    const ParentTypeMap& parentTypePatterns, const DirectSubTypeMap& directSubtypes, CHIRBuilder& builder,
    const std::function<bool(const CustomTypeDef&)>& isSubtypeSetComplete)
{
    std::vector<Type*> result{&parentType};
    std::unordered_set<Type*> visited{&parentType};
    std::vector<ClassType*> workList{&parentType};
    while (!workList.empty()) {
        auto current = workList.back();
        workList.pop_back();
        if (current->CanBeInherited() && !isSubtypeSetComplete(*current->GetClassDef())) {
            return std::nullopt;
        }
        auto it = parentTypePatterns.find(current->GetClassDef());
        if (it == parentTypePatterns.end()) {
            continue;
        }
        for (auto pattern : it->second) {
            std::unordered_map<const GenericType*, Type*> replaceTable;
            auto match = MatchParent(*pattern, *current, builder, replaceTable);
            if (match == ParentMatch::DISJOINT) {
                continue;
            }
            if (match == ParentMatch::PARTIAL) {
                return std::nullopt;
            }
            auto children = directSubtypes.find(pattern);
            if (children == directSubtypes.end()) {
                return std::nullopt;
            }
            for (auto child : children->second) {
                auto subtype = ReplaceRawGenericArgType(*child, replaceTable, builder);
                if (!visited.insert(subtype).second) {
                    continue;
                }
                result.emplace_back(subtype);
                if (subtype->CanBeInherited()) {
                    workList.emplace_back(StaticCast<ClassType*>(subtype));
                }
            }
        }
    }
    return result;
}

} // namespace Cangjie::CHIR
