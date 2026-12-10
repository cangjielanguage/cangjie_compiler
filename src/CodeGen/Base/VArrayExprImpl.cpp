// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements codegen for CHIR Varray creation.
 */

#include "Base/VArrayExprImpl.h"

#include <optional>

#include "CGModule.h"
#include "IRBuilder.h"
#include "Utils/CGUtils.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

using namespace Cangjie;
using namespace CodeGen;

namespace {
llvm::Value* GenerateConstantVArray(
    const IRBuilder2& irBuilder, const CHIR::VArray& varray, const std::string& serialized)
{
    auto chirType = varray.GetResult()->GetType();
    CJC_ASSERT_WITH_MSG(chirType->IsVArray(), "Should not reach here.");
    auto varrayChirType = StaticCast<const CHIR::VArrayType*>(chirType);

    auto varrayCGType = CGType::GetOrCreate(irBuilder.GetCGModule(), varrayChirType);
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
    std::vector<llvm::Constant*> params;
    for (auto element : varray.GetElementValues()) {
        auto value = (irBuilder.GetCGModule() | element)->GetRawValue();
        auto tmp = llvm::dyn_cast<llvm::GlobalVariable>(value);
        params.emplace_back(tmp ? tmp->getInitializer() : llvm::cast<llvm::Constant>(value));
    }
    auto arrayType = llvm::cast<llvm::ArrayType>(varrayCGType->GetLLVMType());
    auto constVal = llvm::ConstantArray::get(arrayType, params);
    return irBuilder.GetCGModule().GetOrCreateGlobalVariable(constVal, serialized, false);
#endif
}
} // namespace

llvm::Value* CodeGen::GenerateVArray(IRBuilder2& irBuilder, const CHIR::VArray& varray)
{
    // let arr1: VArray<Int64, $5> = [1,2,3,4,5]
    auto [isConstantVArray, serialized] = IsConstantVArray(varray);
    if (isConstantVArray) {
        return GenerateConstantVArray(irBuilder, varray, serialized);
    }
    auto chirType = varray.GetResult()->GetType();
    CJC_ASSERT_WITH_MSG(chirType->IsVArray(), "Should not reach here.");
    auto varrayChirType = StaticCast<const CHIR::VArrayType*>(chirType);

    auto varrayCGType = CGType::GetOrCreate(irBuilder.GetCGModule(), varrayChirType);
    auto varrayType = varrayCGType->GetLLVMType();
    auto varrayPtr = irBuilder.CreateEntryAlloca(varrayType, nullptr, "varray");

    for (size_t i = 0; i < static_cast<size_t>(varrayChirType->GetSize()); ++i) {
        auto indexName = "varray.idx" + std::to_string(i) + "E";
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
        auto elementPtr =
            irBuilder.CreateGEP(varrayType, varrayPtr, {irBuilder.getInt64(0), irBuilder.getInt64(i)}, indexName);
#endif
        auto cGValue = (irBuilder.GetCGModule() | varray.GetOperand(i));
        auto& cgCtx = irBuilder.GetCGContext();
        auto& cgMod = irBuilder.GetCGModule();
        auto elementPtrCGType =
            CGType::GetOrCreate(cgMod, CGType::GetRefTypeOf(cgCtx.GetCHIRBuilder(), *varrayChirType->GetElementType()));
        (void)irBuilder.CreateStore(*cGValue, CGValue(elementPtr, elementPtrCGType));
    }
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
    return varrayPtr;
#endif
}

llvm::Value* CodeGen::GenerateVArrayBuilder(IRBuilder2& irBuilder, const CHIR::VArrayBuilderBase& varrayBuilder)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto varrayType = StaticCast<CHIR::VArrayType*>(varrayBuilder.GetResult()->GetType());
    auto size = varrayType->GetSize();
    if (size == 0) {
        return irBuilder.CreateEntryAlloca(*CGType::GetOrCreate(cgMod, varrayType), "varray.empty");
    }
    auto varrayLen = irBuilder.getInt64(size);

    // The two constructors of VArrayBuilder fix which operand is the null placeholder:
    //   constructor        | item           | initFunc
    //   InitVArrayByItem   | repeat value   | Constant(null)
    //   InitVArrayByLambda | Constant(null) | init function
    // So a null initFunc means "initialized by item". The item is not inspected: a repeat value
    // that is a function parameter stays a CHIR::Parameter, and reading that as "no item" made
    // codegen call a null initFunc.
    auto initFunc = varrayBuilder.GetInitFunc();
    auto localInitFunc = DynamicCast<CHIR::LocalVar*>(initFunc);
    bool isInitedByItem = localInitFunc != nullptr && localInitFunc->GetExpr()->IsConstantNull();
    if (isInitedByItem) {
        return irBuilder.VArrayInitedByItem(varrayLen, *(cgMod | varrayBuilder.GetItem()), *varrayType);
    }
    auto autoEnvType = DeRef(*initFunc->GetType());
    CJC_ASSERT(autoEnvType->IsAutoEnvBase());
    return irBuilder.VArrayInitedByLambda(varrayLen, *(cgMod | initFunc), *varrayType);
}
