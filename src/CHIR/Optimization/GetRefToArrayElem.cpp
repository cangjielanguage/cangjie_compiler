// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Optimization/GetRefToArrayElem.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"

using namespace Cangjie::CHIR;

void GetRefToArrayElem::RunOnPackage(const Package& package, CHIRBuilder& builder)
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        RunOnFunc(*func, builder);
    }
}

void GetRefToArrayElem::RunOnFunc(const Function& func, CHIRBuilder& builder)
{
    for (auto block : func.GetBody()->GetBlocks()) {
        for (auto expr : block->GetExpressions()) {
            if (expr->GetExprKind() != ExprKind::INTRINSIC) {
                continue;
            }
            auto intrinsic = StaticCast<Intrinsic*>(expr);
            if (intrinsic->GetIntrinsicKind() != CHIR::IntrinsicKind::ARRAY_GET_UNCHECKED) {
                continue;
            }
            auto users = intrinsic->GetResult()->GetUsers();
            if (!std::all_of(users.begin(), users.end(), [](auto e) { return e->GetExprKind() == ExprKind::FIELD; })) {
                continue;
            }
            // Materialize fields at the read, in its owning block. Nested
            // lambdas then capture field values rather than array element refs.
            auto callContext = IntrisicCallContext {
                .kind = IntrinsicKind::ARRAY_GET_REF_UNCHECKED,
                .args = intrinsic->GetArgs()
            };
            auto arrayGetRef = builder.CreateExpression<Intrinsic>(
                builder.GetType<RefType>(intrinsic->GetResult()->GetType()), callContext, intrinsic->GetParentBlock());
            arrayGetRef->CopyBaseInfoFrom(*intrinsic);
            for (auto user : users) {
                auto field = StaticCast<Field*>(user);
                auto fieldTy = field->GetResult()->GetType();
                auto getElemRef = builder.CreateExpression<GetElementRef>(builder.GetType<RefType>(fieldTy),
                    arrayGetRef->GetResult(), field->GetPath(), intrinsic->GetParentBlock());
                getElemRef->CopyBaseInfoFrom(*field);
                getElemRef->GetResult()->EnableAttr(Attribute::READONLY);
                auto load = builder.CreateExpression<Load>(
                    fieldTy, getElemRef->GetResult(), intrinsic->GetParentBlock());
                load->CopyBaseInfoFrom(*field);
                getElemRef->MoveAfter(intrinsic);
                load->MoveAfter(getElemRef);
                field->GetResult()->ReplaceWith(*load->GetResult());
                field->RemoveSelfFromBlock();
            }
            intrinsic->ReplaceWith(*arrayGetRef);
        }
    }
}
