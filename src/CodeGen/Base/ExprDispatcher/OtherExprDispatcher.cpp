// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "Base/ExprDispatcher/ExprDispatcher.h"

#include <cinttypes>

#include "Base/ApplyImpl.h"
#include "Base/ArrayImpl.h"
#include "Base/CGTypes/CGType.h"
#include "Base/CHIRExprWrapper.h"
#include "Base/InstanceOfImpl.h"
#include "Base/IntrinsicsDispatcher.h"
#include "Base/InvokeImpl.h"
#include "Base/SpawnExprImpl.h"
#include "Base/TupleExprImpl.h"
#include "Base/TypeCastImpl.h"
#include "Base/VArrayExprImpl.h"
#include "CGModule.h"
#include "IRAttribute.h"
#include "IRBuilder.h"
#include "Utils/CGUtils.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Type/ClassDef.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace {
using namespace Cangjie;
using namespace CodeGen;

llvm::Value* HandleApplyExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    irBuilder.EmitLocation(CHIRExprWrapper(chirExpr));
    return GenerateApply(irBuilder, CHIRApplyWrapper(StaticCast<const CHIR::Apply&>(chirExpr)));
}

llvm::Value* HandleInvokeExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    irBuilder.EmitLocation(CHIRExprWrapper(chirExpr));
    return GenerateInvoke(irBuilder, CHIRInvokeWrapper(StaticCast<const CHIR::Invoke&>(chirExpr)));
}

llvm::Value* HandleInvokeStaticExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    irBuilder.EmitLocation(CHIRExprWrapper(chirExpr));
    return GenerateInvokeStatic(irBuilder, CHIRInvokeStaticWrapper(StaticCast<const CHIR::InvokeStatic&>(chirExpr)));
}

llvm::Value* HandleDebugExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& debug = StaticCast<const CHIR::Debug&>(chirExpr);
    auto& cgMod = irBuilder.GetCGModule();
    auto cgVal = *(cgMod | debug.GetValue());
    auto rawVal = cgVal.GetRawValue();
    // Usually value is a local variable,
    // when it is a global variable, it means that it is a const literal and be lifted to global.
    if (!rawVal->getType()->isVoidTy() && !llvm::isa<llvm::GlobalObject>(rawVal)) {
        rawVal->setName(debug.GetSrcCodeIdentifier());
    }
    if (!irBuilder.GetCGContext().GetCompileOptions().enableCompileDebug) {
        return nullptr;
    }
    auto ty = DeRef(*debug.GetValue()->GetType());
    bool isBoxClass = ty->IsClass() && IsCapturedClass(*StaticCast<CHIR::ClassType*>(ty)->GetClassDef());
    auto hasSize = CGType::GetOrCreate(cgMod, ty)->GetSize();
    if (!IsReferenceType(*ty, cgMod) && hasSize && ty->IsGenericRelated()) {
        irBuilder.CreateBoxedValueForValueType(debug, cgVal);
    } else if (debug.GetValue()->IsParameter()) {
        irBuilder.CreateValuePointer(debug, cgVal);
    } else if (!llvm::isa<llvm::AllocaInst>(cgVal.GetRawValue())) {
        CJC_ASSERT(!llvm::isa<llvm::AllocaInst>(cgVal.GetRawValue()) == (!hasSize && !ty->IsClass()));
        irBuilder.CreateLocalVarPointer(debug, cgVal);
    } else if (isBoxClass) {
        irBuilder.CreateUnBoxDeclare(debug, cgVal);
    } else {
        irBuilder.EmitDeclare(debug);
    }
    return rawVal;
}

llvm::Value* HandleFieldExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& field = StaticCast<const CHIR::Field&>(chirExpr);
    auto& cgMod = irBuilder.GetCGModule();
    auto base = cgMod | field.GetBase();

    if (auto lv = DynamicCast<CHIR::LocalVar>(field.GetBase())) {
        auto typeCast = DynamicCast<CHIR::TypeCast*>(lv->GetExpr());
        if (typeCast && typeCast->GetSourceValue()->GetType()->IsEnum() && typeCast->GetTargetType()->IsTuple()) {
            return irBuilder.CreateEnumGEP(field);
        }
    }
    if (field.GetBase()->GetType()->IsEnum()) {
        return irBuilder.CreateEnumGEP(field);
    }
    if (base->GetCGType()->IsPointerType()) {
        auto val = irBuilder.CreateGEP(*base, field.GetPath());
        if (base->GetRawValue()->getType()->getPointerAddressSpace() == 1U) {
            cgMod.GetCGContext().SetBasePtr(val.GetRawValue(), base->GetRawValue());
        }
        return irBuilder.CreateLoad(val);
    } else {
        std::vector<unsigned> idxes;
        for (auto idx : field.GetPath()) {
            idxes.emplace_back(idx);
        }
        return irBuilder.CreateExtractValue(base->GetRawValue(), idxes);
    }
}

llvm::Value* HandleTypecastExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    return GenerateTypeCast(irBuilder, StaticCast<const CHIR::TypeCast&>(chirExpr));
}

llvm::Value* HandleTupleExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& tuple = StaticCast<const CHIR::Tuple&>(chirExpr);
    if (tuple.GetResult()->GetType()->IsEnum()) {
        return GenerateEnum(irBuilder, tuple);
    } else if (tuple.GetResult()->GetType()->IsStruct()) {
        return GenerateStruct(irBuilder, tuple);
    }
    return GenerateNativeTuple(irBuilder, tuple);
}

llvm::Value* HandleVArrayExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& varray = StaticCast<const CHIR::VArray&>(chirExpr);
    return GenerateVArray(irBuilder, varray);
}

llvm::Value* HandleVArrayBuilderExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& varray = StaticCast<const CHIR::VArrayBuilder&>(chirExpr);
    return GenerateVArrayBuilder(irBuilder, varray);
}

llvm::Value* HandleIntrinsicExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    irBuilder.EmitLocation(CHIRExprWrapper(chirExpr));
    return GenerateIntrinsic(irBuilder, StaticCast<const CHIR::IntrinsicBase&>(chirExpr));
}

llvm::Value* HandleRawArrayLiteralInitExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& literalRawArrayInit = StaticCast<const CHIR::RawArrayLiteralInit&>(chirExpr);
    return irBuilder.CallArrayIntrinsicInitWithContent(literalRawArrayInit);
}

llvm::Value* HandleRawArrayAllocateExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    return GenerateRawArrayAllocate(irBuilder, StaticCast<const CHIR::RawArrayAllocate&>(chirExpr));
}

llvm::Value* HandleRawArrayInitByValueExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& rawArrayInitByValue = StaticCast<const CHIR::RawArrayInitByValue&>(chirExpr);
    return GenerateRawArrayInitByValue(irBuilder, rawArrayInitByValue);
}

llvm::Value* HandleInstanceOfExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& instanceOf = StaticCast<const CHIR::InstanceOf&>(chirExpr);
    return GenerateInstanceOf(irBuilder, instanceOf);
}

llvm::Value* HandleSpawnExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    return GenerateSpawn(irBuilder, StaticCast<const CHIR::Spawn&>(chirExpr));
}

llvm::Value* HandleGetExceptionExpr(IRBuilder2& irBuilder, const CHIR::Expression&)
{
    return irBuilder.CallExceptionIntrinsicGetExceptionValue();
}

llvm::Value* HandleCastToGenericExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& chirBuilder = irBuilder.GetCGContext().GetCHIRBuilder();
    auto& castToGenericExpr = StaticCast<const CHIR::CastToGeneric&>(chirExpr);
    auto& cgMod = irBuilder.GetCGModule();
    auto cgVal = *(cgMod | castToGenericExpr.GetSourceValue());
    auto srcCGType = CGType::GetOrCreate(cgMod, castToGenericExpr.GetSourceType());
    auto targetCGType = CGType::GetOrCreate(cgMod, castToGenericExpr.GetTargetType());
    CJC_ASSERT_WITH_MSG(srcCGType->GetSize(), "Source type must have size.");
    if (srcCGType->IsReference() && castToGenericExpr.GetTargetType()->IsGeneric()) {
        return cgVal.GetRawValue();
    }
    if (srcCGType->GetSize() == targetCGType->GetSize()) {
        return cgVal.GetRawValue();
    }
    auto srcCHIRType = castToGenericExpr.GetSourceType();
    auto srcPointeeTy = DeRef(*srcCHIRType);
    // 1. Allocate memory for boxing srcValue.
    llvm::Value* temp = irBuilder.CallClassIntrinsicAlloc(*srcPointeeTy, srcPointeeTy->IsLocalRegion(chirBuilder));
    // 2. store srcValue to temp. The cast result's region follows the source pointee's
    // modal, so its payload slots need the modal-aware barrier (mirrors HandleBoxExpr).
    auto payloadWriteKind =
        srcPointeeTy->IsLocalRegion(chirBuilder) ? ModalWriteKind::MAYBE_LOCAL : ModalWriteKind::NONE;
    auto payloadPtr = irBuilder.GetPayloadFromObject(temp);

    auto addr = irBuilder.CreateBitCast(payloadPtr,
        srcCHIRType->IsRef() ? srcCGType->GetPointerElementType()->GetLLVMType()->getPointerTo(1U)
                             : srcCGType->GetLLVMType()->getPointerTo(1));
    auto addrType = CGType::GetOrCreate(cgMod,
        srcCHIRType->IsRef() ? srcCHIRType : CGType::GetRefTypeOf(cgMod.GetCGContext().GetCHIRBuilder(), *srcCHIRType),
        CGType::TypeExtraInfo(1U));
    (void)irBuilder.CreateStore(cgVal, CGValue(addr, addrType), nullptr, payloadWriteKind);
    return temp;
}

static llvm::Value* CopyBoxedInterfaceValue(
    IRBuilder2& irBuilder, const CHIR::Type& sourceType, llvm::Value* source, bool local)
{
    auto typeInfo = irBuilder.CreateTypeInfo(sourceType);
    auto size = irBuilder.GetSizeFromTypeInfo(typeInfo);
    auto box = irBuilder.CallIntrinsicAllocaGeneric({typeInfo, size}, local);
    irBuilder.CallIntrinsicAssignGeneric({box, source, typeInfo}, local);
    return box;
}

llvm::Value* HandleBoxExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& chirBuilder = irBuilder.GetCGContext().GetCHIRBuilder();
    auto& boxExpr = StaticCast<const CHIR::Box&>(chirExpr);
    auto& cgMod = irBuilder.GetCGModule();
    auto srcObject = boxExpr.GetSourceValue();
    auto cgVal = *(cgMod | srcObject);
    auto srcCHIRType = boxExpr.GetSourceType();
    auto srcCGType = CGType::GetOrCreate(cgMod, srcCHIRType);
    auto result = GenerateGenericTypeCast(irBuilder, cgVal, *srcCHIRType, *boxExpr.GetResult()->GetType());
    if (result) {
        return result;
    }

    if (srcCGType->IsReference()) {
        return cgVal.GetRawValue();
    }

    // The CHIR type system decides which region the box lives in: the box result type carries
    // the modal of the destination.
    auto boxResultType = boxExpr.GetTargetType()->StripAllRefs();
    CJC_NULLPTR_CHECK(boxResultType);
    bool boxInLocalRegion = boxResultType->IsLocalRegion(chirBuilder);
    auto boxPayloadWriteKind = boxInLocalRegion ? ModalWriteKind::MAYBE_LOCAL : ModalWriteKind::NONE;

    if (srcCGType->GetSize()) {
        // 1. Allocate memory for boxing srcValue.
        llvm::Value* temp = irBuilder.CallClassIntrinsicAlloc(*DeRef(*srcCHIRType), boxInLocalRegion);
        // 2. store srcValue to temp
        auto payloadPtr = irBuilder.GetPayloadFromObject(temp);
        auto addr = irBuilder.CreateBitCast(payloadPtr,
            srcCHIRType->IsRef() ? srcCGType->GetPointerElementType()->GetLLVMType()->getPointerTo(1U)
                                 : srcCGType->GetLLVMType()->getPointerTo(1));
        auto addrType = CGType::GetOrCreate(cgMod,
            srcCHIRType->IsRef() ? srcCHIRType
                                 : CGType::GetRefTypeOf(cgMod.GetCGContext().GetCHIRBuilder(), *srcCHIRType),
            CGType::TypeExtraInfo(1U));
        (void)irBuilder.CreateStore(cgVal, CGValue(addr, addrType), nullptr, boxPayloadWriteKind);
        return temp;
    } else if (IsThisArgOfStructMethod(*srcObject)) {
        auto tmp = irBuilder.CallClassIntrinsicAlloc(*DeRef(*srcCHIRType), boxInLocalRegion);
        auto payloadPtr = irBuilder.GetPayloadFromObject(tmp);
        auto size = irBuilder.GetLayoutSize_32(*DeRef(*srcCHIRType));
        llvm::Value* srcValue = cgVal.GetRawValue();
        auto curFunc = irBuilder.GetInsertFunction();
        if (curFunc && curFunc->hasFnAttribute(THIS_PARAM_HAS_TI_ATTR)) {
            srcValue = irBuilder.GetPayloadFromObject(srcValue);
        }
        // Note: in this branch, it means:
        // - we are assigning a "struct" that doesn't begin with TypeInfo* to an address
        //   that should begin with TypeInfo*.
        // - we are in the scope of a struct instance method(without "$withTI" postfix),
        //   the "struct" mentioned above is the `this` parameter of the method.
        if (IsTypeContainsRef(srcCGType->GetLLVMType())) {
            irBuilder.CallGCWriteAgg(
                srcCGType->GetLayoutType(), {tmp, payloadPtr, srcValue, size}, boxPayloadWriteKind);
        } else {
            irBuilder.CreateMemCpy(payloadPtr, llvm::MaybeAlign(), srcValue, llvm::MaybeAlign(), size);
        }
        return tmp;
    }
    if (srcCHIRType->IsStruct()) {
        auto targetClass = DynamicCast<CHIR::ClassType>(boxResultType);
        if (targetClass && targetClass->GetClassDef()->IsInterface()) {
            return CopyBoxedInterfaceValue(irBuilder, *srcCHIRType, cgVal.GetRawValue(), boxInLocalRegion);
        }
    }
    return cgVal.GetRawValue();
}

llvm::Value* HandleUnBoxExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto& unboxExpr = StaticCast<const CHIR::UnBoxToValue&>(chirExpr);
    auto cgVal = (cgMod | unboxExpr.GetSourceValue());
    auto targetCHIRType = unboxExpr.GetTargetType();
    auto targetCGType = CGType::GetOrCreate(cgMod, targetCHIRType);
    // if unbox a boxtype parameter, need to check the real type from OverrideSrcFuncType
    // and if the real type has size, then we just return the src value
    auto srcFuncType = chirExpr.GetTopLevelFunc()->Get<CHIR::OverrideSrcFuncType>();
    if (srcFuncType && unboxExpr.GetSourceValue()->IsParameter() && DeRef(*unboxExpr.GetSourceType())->IsBox()) {
        for (size_t i = 0; i < chirExpr.GetTopLevelFunc()->GetNumOfParams(); i++) {
            if (unboxExpr.GetSourceValue() == chirExpr.GetTopLevelFunc()->GetParam(i)) {
                auto cgParamType = CGType::GetOrCreate(cgMod, srcFuncType->GetParamType(i));
                if (cgParamType->GetSize()) {
                    return cgVal->GetRawValue();
                }
                break;
            }
        }
    }
    if (targetCGType->IsReference()) {
        return cgVal->GetRawValue();
    }
    // For UnBoxToValue(%0, ValueType&)
    if (targetCHIRType->IsRef()) {
        return irBuilder.GetPayloadFromObject(cgVal->GetRawValue());
    }
    if (targetCGType->GetSize()) {
        auto elementType = targetCGType->GetLLVMType();
        auto srcPayload = irBuilder.GetPayloadFromObject(cgVal->GetRawValue());
        auto castedPayload = irBuilder.CreateBitCast(srcPayload, elementType->getPointerTo(1U));
        return irBuilder.CreateLoad(elementType, castedPayload);
    }
    return cgVal->GetRawValue();
}

llvm::Value* HandleCastToConcreteExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& chirBuilder = irBuilder.GetCGContext().GetCHIRBuilder();
    auto& cgMod = irBuilder.GetCGModule();
    auto& castToConcreteExpr = StaticCast<const CHIR::CastToConcrete&>(chirExpr);

    auto sourceValue = castToConcreteExpr.GetSourceValue();
    auto cgVal = *(cgMod | sourceValue);
    auto targetCHIRType = castToConcreteExpr.GetTargetType();
    auto targetCGType = CGType::GetOrCreate(cgMod, targetCHIRType);
    CJC_ASSERT_WITH_MSG(targetCGType->GetSize(), "target type must have size");
    auto srcCHIRType = castToConcreteExpr.GetSourceType();
    const CGType* srcCGType = CGType::GetOrCreate(cgMod, srcCHIRType);

    if (IsGenericRef(*srcCHIRType)) {
        CJC_ASSERT(sourceValue->IsLocalVar());
        auto localVarExpr = StaticCast<CHIR::LocalVar>(sourceValue)->GetExpr();
        if (localVarExpr->GetExprKind() == CHIR::ExprKind::GET_ELEMENT_REF) {
            srcCHIRType = srcCHIRType->GetTypeArgs()[0];
            auto [handleRefBB, handleNonRefBB, handleEndBB] =
                Vec2Tuple<3>(irBuilder.CreateAndInsertBasicBlocks({"handle_ref", "handle_non_ref", "handle_end"}));
            auto srcTi = irBuilder.CreateTypeInfo(*srcCHIRType);
            irBuilder.CreateCondBr(irBuilder.CreateTypeInfoIsReferenceCall(srcTi), handleRefBB, handleNonRefBB);

            irBuilder.SetInsertPoint(handleRefBB);
            srcCGType = srcCGType->GetPointerElementType();
            auto tmp1 = irBuilder.CreateLoad(cgVal);
            irBuilder.CreateBr(handleEndBB);

            irBuilder.SetInsertPoint(handleNonRefBB);
            auto sizeOfSrc = irBuilder.GetSizeFromTypeInfo(srcTi);
            // 1. Allocate memory for boxing srcValue.
            llvm::Value* temp =
                irBuilder.CallIntrinsicAllocaGeneric({srcTi, sizeOfSrc}, targetCHIRType->IsLocalRegion(chirBuilder));
            // 2. store srcValue to temp
            auto basePtrOfSrc = cgMod.GetCGContext().GetBasePtrOf(cgVal.GetRawValue());
            std::vector<llvm::Value*> copyGenericParams{temp, basePtrOfSrc, cgVal.GetRawValue(), sizeOfSrc};
            irBuilder.CallGCReadGeneric(copyGenericParams);
            irBuilder.CreateBr(handleEndBB);

            irBuilder.SetInsertPoint(handleEndBB);
            auto phi = irBuilder.CreatePHI(targetCGType->GetLLVMType(), 2U); // 2U: ref and nonRef branch
            phi->addIncoming(tmp1, handleRefBB);
            phi->addIncoming(temp, handleNonRefBB);
            cgMod.GetCGContext().SetBoxedValueMap(phi, cgVal.GetRawValue());

            cgVal = CGValue(phi, srcCGType);
        } else {
            srcCHIRType = srcCHIRType->GetTypeArgs()[0];
            srcCGType = srcCGType->GetPointerElementType();
            cgVal = CGValue(irBuilder.CreateLoad(cgVal), srcCGType);
        }
    }

    if (srcCHIRType->IsGeneric() && targetCGType->IsReference()) {
        return cgVal.GetRawValue();
    }

    if (targetCGType->GetSize() == srcCGType->GetSize()) {
        return cgVal.GetRawValue();
    }

    auto elementType = targetCGType->GetLLVMType();
    auto srcPayload = irBuilder.CreateBitCast(
        irBuilder.GetPayloadFromObject(cgVal.GetRawValue()), elementType->getPointerTo(1U));
    return irBuilder.CreateLoad(elementType, srcPayload);
}

llvm::Value* HandleUnBoxToRefExpr(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto& unboxToRefExpr = StaticCast<const CHIR::UnBoxToRef&>(chirExpr);
    auto cgVal = (cgMod | unboxToRefExpr.GetSourceValue());
    auto targetCHIRType = DeRef(*unboxToRefExpr.GetTargetType());
    auto targetCGType = CGType::GetOrCreate(cgMod, targetCHIRType);
    if (targetCGType->GetSize()) {
        return irBuilder.GetPayloadFromObject(cgVal->GetRawValue());
    } else {
        return cgVal->GetRawValue();
    }
}

llvm::Value* HandleGetRTTI(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& chirBuilder = irBuilder.GetCGContext().GetCHIRBuilder();
    auto& cgMod = irBuilder.GetCGModule();
    auto& expr = StaticCast<const CHIR::GetRTTI&>(chirExpr);
    auto value = irBuilder.GetTypeInfoFromObject(**(cgMod | expr.GetOperand()),
        DeRef(*expr.GetOperand()->GetType())->IsLocalRegion(chirBuilder));
    return irBuilder.CreateBitCast(value, CGType::GetOrCreateTypeInfoPtrType(cgMod.GetLLVMContext()));
}

llvm::Value* HandleGetRTTIStatic(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto& expr = StaticCast<const CHIR::GetRTTIStatic&>(chirExpr);
    auto value = irBuilder.CreateTypeInfo(*expr.GetRTTIType());
    return irBuilder.CreateBitCast(value, CGType::GetOrCreateTypeInfoPtrType(cgMod.GetLLVMContext()));
}

llvm::Value* HandleStartRegion(IRBuilder2& irBuilder, [[maybe_unused]] const CHIR::Expression& chirExpr)
{
    irBuilder.CallIntrinsicFunction(
        llvm::Type::getVoidTy(irBuilder.GetLLVMContext()), "CJ_MCC_StartLocalRegion", {});
    return nullptr;
}

llvm::Value* HandleEndRegion(IRBuilder2& irBuilder, [[maybe_unused]] const CHIR::Expression& chirExpr)
{
    auto call = irBuilder.CallIntrinsicFunction(
        llvm::Type::getVoidTy(irBuilder.GetLLVMContext()), "CJ_MCC_EndLocalRegion", {});
    // The local-region stub obtains the region owner from the caller's frame pointer. A tail call would tear down
    // the current frame before entering the stub and make it close the caller's region instead.
    if (auto callInst = llvm::dyn_cast<llvm::CallInst>(call)) {
        callInst->setTailCallKind(llvm::CallInst::TCK_NoTail);
    }
    return nullptr;
}
} // namespace

namespace Cangjie::CodeGen {
llvm::Value* HandleOthersExpression(IRBuilder2& irBuilder, const CHIR::Expression& chirExpr)
{
    CJC_ASSERT(chirExpr.GetExprMajorKind() == CHIR::ExprMajorKind::OTHERS);
    static const std::unordered_map<CHIR::ExprKind, std::function<llvm::Value*(IRBuilder2&, const CHIR::Expression&)>>
        handleExprMap = {
            {CHIR::ExprKind::APPLY, HandleApplyExpr}, {CHIR::ExprKind::INVOKE, HandleInvokeExpr},
            {CHIR::ExprKind::INVOKESTATIC, HandleInvokeStaticExpr}, {CHIR::ExprKind::DEBUGEXPR, HandleDebugExpr},
            {CHIR::ExprKind::FIELD, HandleFieldExpr}, {CHIR::ExprKind::CLASS_STATIC_CAST, HandleTypecastExpr},
            {CHIR::ExprKind::NUMERIC_CAST, HandleTypecastExpr},
            {CHIR::ExprKind::TUPLE, HandleTupleExpr}, {CHIR::ExprKind::VARRAY, HandleVArrayExpr},
            {CHIR::ExprKind::VARRAY_BUILDER, HandleVArrayBuilderExpr},
            {CHIR::ExprKind::INTRINSIC, HandleIntrinsicExpr},
            {CHIR::ExprKind::RAW_ARRAY_LITERAL_INIT, HandleRawArrayLiteralInitExpr},
            {CHIR::ExprKind::RAW_ARRAY_ALLOCATE, HandleRawArrayAllocateExpr},
            {CHIR::ExprKind::RAW_ARRAY_INIT_BY_VALUE, HandleRawArrayInitByValueExpr},
            {CHIR::ExprKind::INSTANCEOF, HandleInstanceOfExpr}, {CHIR::ExprKind::SPAWN, HandleSpawnExpr},
            {CHIR::ExprKind::GET_EXCEPTION, HandleGetExceptionExpr}, {CHIR::ExprKind::BOX, HandleBoxExpr},
            {CHIR::ExprKind::UNBOX_TO_VALUE, HandleUnBoxExpr},
            {CHIR::ExprKind::CAST_TO_GENERIC, HandleCastToGenericExpr},
            {CHIR::ExprKind::CAST_TO_CONCRETE, HandleCastToConcreteExpr},
            {CHIR::ExprKind::UNBOX_TO_REF, HandleUnBoxToRefExpr},
            {CHIR::ExprKind::GET_RTTI, HandleGetRTTI},
            {CHIR::ExprKind::GET_RTTI_STATIC, HandleGetRTTIStatic},
            {CHIR::ExprKind::START_REGION, HandleStartRegion},
            {CHIR::ExprKind::END_REGION, HandleEndRegion},
    };
    if (auto found = handleExprMap.find(chirExpr.GetExprKind()); found != handleExprMap.end()) {
        irBuilder.EmitLocation(CHIRExprWrapper(chirExpr));
        return found->second(irBuilder, chirExpr);
    }
    auto exprKindStr = std::to_string(static_cast<uint64_t>(chirExpr.GetExprKind()));
    CJC_ASSERT_WITH_MSG(false, std::string("Unexpected CHIRExprKind: " + exprKindStr + "\n").c_str());
    return nullptr;
}
} // namespace Cangjie::CodeGen
