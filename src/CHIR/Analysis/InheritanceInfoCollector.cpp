// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Analysis/InheritanceInfoCollector.h"

#include "cangjie/CHIR/IR/Type/ExtendDef.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Utils/Utils.h"

namespace Cangjie::CHIR {

void InheritanceInfoCollector::Collect(SubTypeMap& subtypeMap, DefsMap& defsMap) const
{
    // Record every parent→child edge visible in this package. Closed-world policy
    // belongs in Devirtualization::CollectAllSubTypes / IsSubtypeSetComplete.
    for (const auto customTypeDef : package->GetAllCustomTypeDef()) {
        auto subType = customTypeDef->GetType();
        auto defType = subType;
        if (customTypeDef->IsExtend()) {
            if (auto customTy = DynamicCast<CustomType*>(subType)) {
                defType = customTy->GetCustomTypeDef()->GetType();
            }
        }

        defsMap[defType].emplace_back(customTypeDef);
        for (auto parentTy : customTypeDef->GetSuperTypesInCurDef()) {
            auto parentDef = parentTy->GetClassDef();
            if (IsCoreObject(*parentDef)) {
                continue;
            }
            // Keep the extended type's structure and generic parameters paired
            // with its parent: extend<T> Wrap<Wrap<T>> <: I<T> contributes
            // I<T> -> Wrap<Wrap<T>>, rather than Wrap's unrelated raw type.
            subtypeMap[parentDef].emplace_back(InheritanceInfo{parentTy, subType});
        }
    }
}

} // namespace Cangjie::CHIR
