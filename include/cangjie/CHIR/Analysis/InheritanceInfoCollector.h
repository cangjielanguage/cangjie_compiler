// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * Collect parent-child inheritance relationships for de-virtualization.
 */

#ifndef CANGJIE_CHIR_ANALYSIS_INHERITANCE_INFO_COLLECTOR_H
#define CANGJIE_CHIR_ANALYSIS_INHERITANCE_INFO_COLLECTOR_H

#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include "cangjie/CHIR/IR/Package.h"
#include "cangjie/CHIR/IR/Type/ClassDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"

namespace Cangjie::CHIR {

class InheritanceInfoCollector {
public:
    using ParentTypeMap = std::unordered_map<ClassDef*, std::vector<ClassType*>>;
    using DirectSubTypeMap = std::unordered_map<ClassType*, std::vector<Type*>>;

    explicit InheritanceInfoCollector(const Package* package) : package(package)
    {
    }

    /// Record all parent→child edges visible in this package (no closed-world filter).
    void Collect(ParentTypeMap& parentTypePatterns, DirectSubTypeMap& directSubtypes) const;

    /// Traverse the direct inheritance indexes for this parent type. Stop and
    /// return nullopt as soon as completeness cannot be proved. Multiple receiver
    /// types are retained so the caller can compare their method implementations.
    static std::optional<std::vector<Type*>> CollectCandidates(ClassType& parentType,
        const ParentTypeMap& parentTypePatterns, const DirectSubTypeMap& directSubtypes, CHIRBuilder& builder,
        const std::function<bool(const CustomTypeDef&)>& isSubtypeSetComplete);

private:
    const Package* package;
};

} // namespace Cangjie::CHIR

#endif
