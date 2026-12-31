// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file generate mut func wrapper
 */

#ifndef CANGJIE_CHIR_WRAP_MUT_FUNC_H
#define CANGJIE_CHIR_WRAP_MUT_FUNC_H

#include <map>
#include <tuple>

#include "cangjie/CHIR/IR/CHIRBuilder.h"
#include "cangjie/CHIR/IR/Type/ExtendDef.h"

namespace Cangjie {
namespace CHIR {
class WrapMutFunc {
public:
    using WrapperMap = std::map<std::tuple<const CustomTypeDef*, const ClassType*, size_t>, Function*>;

    WrapMutFunc(CHIRBuilder& b);

    /**
     * @brief Create wrapper func for mut method.
     *
     * @param customTypeDef Visit all mut methods in this CustomTypeDef.
     */
    void Run(CustomTypeDef& customTypeDef);

    /**
     * @brief Return wrappers indexed by the owning definition, source interface instance and vtable offset.
     */
    WrapperMap&& GetWrappers();

private:
    Function* CreateMutFuncWrapper(
        Function& rawFunc, CustomTypeDef& curDef, ClassType& srcClassTy, const Type& instParentType);

    CHIRBuilder& builder;
    std::unordered_map<std::string, Function*> wrapperFuncs;
    WrapperMap wrappers;
};
}
}
#endif
