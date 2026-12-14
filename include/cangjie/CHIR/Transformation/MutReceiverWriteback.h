// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_CHIR_TRANSFORMATION_MUT_RECEIVER_WRITEBACK_H
#define CANGJIE_CHIR_TRANSFORMATION_MUT_RECEIVER_WRITEBACK_H

#include "cangjie/CHIR/IR/CHIRBuilder.h"

namespace Cangjie::CHIR {
/** Make mut receiver writeback explicit once during canonicalization, before optimization. */
class MutReceiverWriteback {
public:
    MutReceiverWriteback(Package& package, CHIRBuilder& builder);
    void Run();

private:
    struct ReceiverWriteback {
        FuncCall* call;
        Value* storage;
        Value* receiver;
    };

    void AppendWriteback(Value& storage, Value& receiver, Block& block, const DebugLocation& location);
    Expression* CreateTryCall(FuncCall& call, Block& success, Block& error);
    void AddWriteback(const ReceiverWriteback& info);

    Package& package;
    CHIRBuilder& builder;
};
} // namespace Cangjie::CHIR

#endif
