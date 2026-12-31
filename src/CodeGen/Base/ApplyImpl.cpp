// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements codegen for CHIR Apply.
 */

#include "Base/ApplyImpl.h"

#include "Base/CHIRExprWrapper.h"
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
#include "CJNative/CGCFFI.h"
#endif
#include "IRAttribute.h"
#include "IRBuilder.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Type/Type.h"

using namespace Cangjie;
using namespace CodeGen;

namespace {
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
// Only integers narrower than 32 bits take part in the C signext/zeroext ABI; wider
// integers always occupy their register as a whole.
constexpr unsigned int SUB_WORD_INT_BIT_WIDTH = 32;

bool IsSubWordIntType(const CHIR::Type& chirTy, const llvm::Type& loweredTy)
{
    if (!chirTy.IsBoolean() && !chirTy.IsInteger()) {
        return false;
    }
    auto intTy = llvm::dyn_cast<llvm::IntegerType>(&loweredTy);
    return intTy != nullptr && intTy->getBitWidth() < SUB_WORD_INT_BIT_WIDTH;
}

unsigned ParamSlotCount(ProcessKind kind)
{
    if (kind == ProcessKind::SKIP) {
        return 0;
    }
    return kind == ProcessKind::EXPAND ? 2U : 1U;
}

void AddSubWordIntParamAttrs(const CGModule& cgMod, const CHIR::FuncType& funcTy, llvm::CallBase& callInst, bool sret,
    const std::vector<ProcessKind>* kinds)
{
    unsigned callArgIdx = sret ? 1U : 0U;
    auto chirParamTys = funcTy.GetParamTypes();
    CJC_ASSERT(!kinds || kinds->size() == chirParamTys.size());
    for (size_t i = 0; i < chirParamTys.size(); ++i) {
        auto chirParamTy = chirParamTys[i];
        CJC_NULLPTR_CHECK(chirParamTy);
        bool occupiesNoSlot = kinds ? (*kinds)[i] == ProcessKind::SKIP : IsZeroSizedTypeInC(cgMod, *chirParamTy);
        if (occupiesNoSlot) {
            continue; // no register slot: GetCFuncType skipped it when building the args
        }
        if (callArgIdx >= callInst.arg_size()) {
            break; // reachable only if the arg layout drifted; never index past the call
        }
        if (IsSubWordIntType(*chirParamTy, *callInst.getArgOperand(callArgIdx)->getType())) {
            auto extendAttr = chirParamTy->IsSignedInteger() ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
            AddParamAttr(&callInst, callArgIdx, llvm::Attribute::NoUndef);
            AddParamAttr(&callInst, callArgIdx, extendAttr);
        }
        callArgIdx += kinds ? ParamSlotCount((*kinds)[i]) : 1U;
    }
}

// Map each CHIR parameter to its LLVM argument slot through the platform ABI kinds and attach
// byval to INDIRECT parameters. A CHIR parameter can occupy 0, 1, or 2 LLVM slots, so deriving
// its index from the CHIR parameter list or from LLVM type sizes misplaces attributes.
void AddByValAttrsForWrapperCall(const CGModule& cgMod, const CHIR::FuncType& funcTy,
    const llvm::FunctionType* varFuncTy, llvm::Function* func, llvm::CallBase& callInst, bool sret,
    const std::vector<ProcessKind>& kinds)
{
    auto chirParamTys = funcTy.GetParamTypes();
    CJC_ASSERT(kinds.size() == chirParamTys.size());
    unsigned idx = sret ? 1U : 0U;
    for (size_t i = 0; i < chirParamTys.size(); ++i) {
        if (kinds[i] == ProcessKind::INDIRECT) {
            CJC_ASSERT(idx < varFuncTy->getNumParams() && idx < callInst.arg_size());
            CJC_ASSERT(idx + 1 < func->arg_size());
            if (idx >= varFuncTy->getNumParams() || idx >= callInst.arg_size() || idx + 1 >= func->arg_size()) {
                break;
            }
            auto paramType = varFuncTy->getParamType(idx);
            CJC_ASSERT(!IsLitStructPtrType(paramType) && IsStructPtrType(paramType));
            if (IsLitStructPtrType(paramType) || !IsStructPtrType(paramType)) {
                idx += ParamSlotCount(kinds[i]);
                continue;
            }
            // 1 means the actual callee.
            auto argument = func->getArg(idx + 1);
            AddByValAttribute(argument, GetTypeAlignment(cgMod, *argument->getType()));
            auto byValAttr =
                llvm::Attribute::getWithByValType(cgMod.GetLLVMContext(), GetPointerElementType(paramType));
            callInst.addParamAttr(idx, byValAttr);
        }
        idx += ParamSlotCount(kinds[i]);
    }
}

void AddAttributeForWrapper(const IRBuilder2& builder, const CHIR::FuncType& funcTy,
    const llvm::FunctionType* varFuncTy, llvm::Function* func, llvm::CallBase& callInst, const bool sret)
{
    AddLinkageTypeMetadata(*func, llvm::GlobalValue::LinkageTypes::InternalLinkage, false);
    AddFnAttr(func, llvm::Attribute::NoInline);
    AddFnAttr(func, llvm::Attribute::get(func->getContext(), CJ2C_ATTR));

    auto& context = builder.GetCGContext();
    auto& options = context.GetCompileOptions();
    auto& cgMod = builder.GetCGModule();
    std::vector<ProcessKind> kinds;
    bool hasKinds = cgMod.GetCGCFFI().TryGetParamKinds(funcTy, kinds);
    AddSubWordIntParamAttrs(cgMod, funcTy, callInst, sret, hasKinds ? &kinds : nullptr);
    if (sret) {
        callInst.addParamAttr(0, llvm::Attribute::NoAlias);
        AddSRetAttribute(func->arg_begin());
        AddSRetAttribute(&callInst);
        if (options.target.os == Triple::OSType::WINDOWS) {
            auto elemType = GetPointerElementType(varFuncTy->getParamType(0));
            auto align = llvm::Align(GetTypeAlignment(cgMod, *elemType));
            auto alignAttr = llvm::Attribute::getWithAlignment(func->getContext(), align);
            callInst.addParamAttr(0, alignAttr);
            func->arg_begin()->addAttr(alignAttr);
        }
    }

    if (options.target.arch == Triple::ArchType::AARCH64) {
        return;
    } else if (func->getReturnType()->isIntegerTy(1)) {
        AddRetAttr(func, llvm::Attribute::ZExt);
        SetZExtAttrForCFunc(callInst);
    }

    if (options.target.os == Triple::OSType::WINDOWS || !hasKinds) {
        return;
    }
    AddByValAttrsForWrapperCall(cgMod, funcTy, varFuncTy, func, callInst, sret, kinds);
}

void GenerateWrapperFuncBody(IRBuilder2& builder, const CHIR::FuncType& funcTy, llvm::FunctionType* varFuncTy,
    llvm::Function* function, const bool sret)
{
    CJC_ASSERT(varFuncTy && function);
    llvm::IRBuilderBase::InsertPointGuard builderGuard(builder);
    auto entryBB = builder.CreateEntryBasicBlock(function, "entry");
    builder.SetInsertPoint(entryBB);
    // Clear debug location info, we don't need it here.
    builder.SetCurrentDebugLocation({});

    // In the wrapper function, we only need to call the actual function pointer and return its return value.
    // First, we construct the arguments to call the actual function pointer.
    std::vector<llvm::Value*> args;
    args.reserve(varFuncTy->getNumParams());
    auto argIt = function->arg_begin();
    if (sret) {
        // In this case, the first parameter of the wrapper function is the pointer to the return value.
        args.push_back(argIt);
        ++argIt;
    }
    // Skip the called function pointer in the wrapper function parameters.
    // The following parameters are the arguments of the called function pointer.
    for (++argIt; argIt != function->arg_end(); ++argIt) {
        args.push_back(argIt);
    }

    auto callInst = builder.LLVMIRBuilder2::CreateCall(varFuncTy, function->getArg(sret ? 1 : 0), args);
    if (varFuncTy->getReturnType()->isVoidTy()) {
        (void)builder.CreateRetVoid();
    } else {
        (void)builder.CreateRet(callInst);
    }

    AddAttributeForWrapper(builder, funcTy, varFuncTy, function, *callInst, sret);
}

/**
 * On cjnative backend, invoking CFunc requires a stub, but indirect invocations cannot be detected.
 * Therefore, in this scenario, we add a wrapper function for the CFunc variable to ensure that the stub function is
 * still used.
 */
llvm::Function* GetIndirectCFuncCallWrapper(IRBuilder2& builder, const CHIR::FuncType& funcTy, llvm::Type* funcPtrType)
{
    llvm::FunctionType* funcType = nullptr;
    auto& cgMod = builder.GetCGModule();
    if (IsLitStructPtrType(funcPtrType)) {
        // In indirect calling scenario, we can get the actual cfunc type by funcTy.
        auto cgType = static_cast<CGFunctionType*>(CGType::GetOrCreate(cgMod, &funcTy));
        CJC_ASSERT(cgType && llvm::isa<llvm::FunctionType>(cgType->GetLLVMFunctionType()));
        funcType = llvm::cast<llvm::FunctionType>(cgType->GetLLVMFunctionType());
    } else {
        funcType = llvm::dyn_cast<llvm::FunctionType>(GetPointerElementType(funcPtrType));
    }
    CJC_NULLPTR_CHECK(funcType);

    // First, we generate a wrapper function based on the type of the called function.
    // The type of the wrapper function complies with the following rules:
    //   1. If the return value is not a structure, or is a structure does not need to be placed in the first parameter
    //      position, we put the actual called function pointer in the first argument, and it's parameters in turn
    //      follow.
    //   2. If the return value is a structure that needs to be placed in the first parameter position, we keep the
    //      return value as the first argument, then put the actual called function pointer in the second argument, and
    //      it's parameters in turn follow.
    std::vector<llvm::Type*> paramTys;
    paramTys.reserve(funcType->getNumParams() + 1);
    auto beginIt = funcType->param_begin();
    auto chirRetTy = funcTy.GetReturnType();
    bool sret =
        IsCommonStruct(*chirRetTy) && !IsZeroSizedTypeInC(cgMod, *chirRetTy) && funcType->getReturnType()->isVoidTy();
    if (sret) {
        CJC_ASSERT_WITH_MSG(!funcType->params().empty(), "CFunc with sret has at least one parameter.");
        paramTys.emplace_back(*funcType->param_begin());
        beginIt++;
    }
    paramTys.emplace_back(funcType->getPointerTo());
    paramTys.insert(paramTys.end(), beginIt, funcType->param_end());
    auto wrapperFuncType = llvm::FunctionType::get(funcType->getReturnType(), paramTys, funcType->isVarArg());
    auto wrapperFunc = cgMod.GetOrInsertFunction("wrapper." + MangleType(funcTy), wrapperFuncType);
    // For CFunc of the same type, we only need to generate one wrapper function. If we get a declaration,
    // it means that this is the first generation, and we need to build its function body then.
    if (wrapperFunc->isDeclaration()) {
        GenerateWrapperFuncBody(builder, funcTy, funcType, wrapperFunc, sret);
    }
    return wrapperFunc;
}

llvm::Function* UpdateCFuncCalleeAndArgs(
    IRBuilder2& builder, const CHIR::FuncType& funcTy, llvm::Value* callee, std::vector<CGValue*>& args)
{
    CJC_NULLPTR_CHECK(callee);
    CJC_ASSERT(funcTy.IsCFunc());
    if (!llvm::isa<llvm::Function>(callee)) {
        auto calleeType = callee->getType();
        auto wrapperFunc = GetIndirectCFuncCallWrapper(builder, funcTy, calleeType);
        auto& cgMod = builder.GetCGModule();
        auto cgType = CGType::GetOrCreate(builder.GetCGModule(), &funcTy);
        // A literal struct pointer type means a cfunc pointer here.
        // So we need insert a bitcast instruction for calling it then.
        if (IsLitStructPtrType(calleeType)) {
            auto cast = builder.CreateBitCast(callee, cgType->GetLLVMType());
            (void)args.insert(args.begin(), cgMod.CreateGhostCFuncArgValue(*cast, *cgType));
        } else {
            (void)args.insert(args.begin(), cgMod.CreateGhostCFuncArgValue(*callee, *cgType));
        }
        return wrapperFunc;
    }
    return llvm::cast<llvm::Function>(callee);
}

inline bool HasAddrSpace(const CGValue* cgVal, unsigned int addrSpace)
{
    auto llvmVal = cgVal->GetRawValue();
    CJC_NULLPTR_CHECK(llvmVal);
    auto llvmType = llvmVal->getType();
    return llvmType->isPointerTy() && llvmType->getPointerAddressSpace() == addrSpace;
}

std::vector<llvm::Value*> CreateCFuncCallArgs(
    IRBuilder2& irBuilder, const std::vector<CGValue*>& argsVal, const CHIR::Type& chirRetTy, bool isSRet)
{
    auto& cgMod = irBuilder.GetCGModule();
    std::vector<llvm::Value*> llvmArgs;
    if (isSRet) {
        llvmArgs.reserve(argsVal.size() + 1);
        auto retVal = irBuilder.CreateEntryAlloca(*CGType::GetOrCreate(cgMod, &chirRetTy));
        llvmArgs.emplace_back(retVal);
    } else {
        llvmArgs.reserve(argsVal.size());
    }
    for (auto cgVal : argsVal) {
        auto& cgValTy = cgVal->GetCGType()->GetOriginal();
        if (IsZeroSizedTypeInC(cgMod, cgValTy)) {
            continue;
        }
        if (HasAddrSpace(cgVal, 1u)) {
            auto cgType = CGType::GetOrCreate(cgMod, &cgValTy);
            auto cast = irBuilder.CreateAddrSpaceCast(cgVal->GetRawValue(), cgType->GetLLVMType());
            llvmArgs.emplace_back(cast);
        } else {
            llvmArgs.emplace_back(cgVal->GetRawValue());
        }
    }
    return llvmArgs;
}

void CopyCalleeDeclAttrsToCallSite(const CGModule& cgMod, llvm::Function& callee, llvm::CallBase& callRet)
{
    const auto& target = cgMod.GetCGContext().GetCompileOptions().target;
    const bool nonAarch64 = target.arch != Triple::ArchType::AARCH64;
    for (auto it = callee.arg_begin(); it != callee.arg_end(); ++it) {
        if (nonAarch64 && it->hasByValAttr()) {
            auto byValAttr =
                llvm::Attribute::getWithByValType(cgMod.GetLLVMContext(), GetPointerElementType(it->getType()));
            AddParamAttr(&callRet, it->getArgNo(), byValAttr);
        }
    }
    // Copy the declaration's extension attributes onto the call site on every target.
    for (auto ext : {llvm::Attribute::SExt, llvm::Attribute::ZExt}) {
        if (callee.hasRetAttribute(ext)) {
            callRet.addRetAttr(ext);
        }
    }
}

void AddSubWordIntParamAttrsForDirectCall(const CGModule& cgMod, llvm::Function& callee, llvm::CallBase& callRet,
    const std::vector<CGValue*>& argsVal, bool isSRet)
{
    // Mark the sub-word integer arguments directly at the call site per the C caller-extends
    // contract, instead of copying the extension attributes from the callee declaration: the
    // attribute set is derived from the CHIR argument types, so it stays correct even when the
    // callee declaration carries no extension attributes. Bool and integer arguments always get
    // noundef; integers lowered to fewer than 32 bits also get signext/zeroext.
    // '<' means variable-length parameters exist in the function: only the fixed parameters,
    // which are the callee declaration's arguments, take the attributes.
    CJC_ASSERT(callee.arg_size() <= callRet.arg_size());
    unsigned callArgIdx = isSRet ? 1U : 0U;
    for (auto cgVal : argsVal) {
        if (callArgIdx >= callee.arg_size() || callArgIdx >= callRet.arg_size()) {
            break; // past the fixed parameters: the vararg tail takes no extension attributes
        }
        auto& cgValTy = cgVal->GetCGType()->GetOriginal();
        if (IsZeroSizedTypeInC(cgMod, cgValTy)) {
            continue; // no register slot: skipped when building llvmArgs above
        }
        if (cgValTy.IsBoolean() || cgValTy.IsInteger()) {
            AddParamAttr(&callRet, callArgIdx, llvm::Attribute::NoUndef);
            auto intArgTy = llvm::dyn_cast<llvm::IntegerType>(callRet.getArgOperand(callArgIdx)->getType());
            if (intArgTy != nullptr && intArgTy->getBitWidth() < SUB_WORD_INT_BIT_WIDTH) {
                auto extendAttr = cgValTy.IsSignedInteger() ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
                AddParamAttr(&callRet, callArgIdx, extendAttr);
            }
        }
        callArgIdx++;
    }
}

llvm::Value* CreateCFuncCallOrInvoke(IRBuilder2& irBuilder, llvm::Function& callee,
    const std::vector<CGValue*>& argsVal, const CHIR::Type& chirRetTy, bool isSRet)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto llvmArgs = CreateCFuncCallArgs(irBuilder, argsVal, chirRetTy, isSRet);
    auto callRet = irBuilder.CreateCallOrInvoke(callee.getFunctionType(), &callee, llvmArgs);
    CopyCalleeDeclAttrsToCallSite(cgMod, callee, *callRet);
    AddSubWordIntParamAttrsForDirectCall(cgMod, callee, *callRet, argsVal, isSRet);
    if (isSRet) {
        AddParamAttr(callRet, 0, llvm::Attribute::NoAlias);
        AddSRetAttribute(callRet);
    }
    return isSRet ? *llvmArgs.begin() : callRet;
}

CGValue* HandleVarargTypePromotion(IRBuilder2& irBuilder, CGValue* argVal)
{
    CJC_NULLPTR_CHECK(argVal);
    using CHIRTypeKind = CHIR::Type::TypeKind;
    auto& cgMod = irBuilder.GetCGModule();
    const auto& chirArgTy = argVal->GetCGType()->GetOriginal();
    llvm::Value* ret = nullptr;
    if (chirArgTy.IsFloat() && chirArgTy.GetTypeKind() != CHIRTypeKind::TYPE_FLOAT64) {
        ret = irBuilder.CreateFPExt(argVal->GetRawValue(), llvm::Type::getDoubleTy(cgMod.GetLLVMContext()));
    } else if (Utils::In(chirArgTy.GetTypeKind(), {CHIRTypeKind::TYPE_INT8, CHIRTypeKind::TYPE_INT16})) {
        ret = irBuilder.CreateSExt(argVal->GetRawValue(), llvm::Type::getInt32Ty(cgMod.GetLLVMContext()));
    } else if (Utils::In(chirArgTy.GetTypeKind(), {CHIRTypeKind::TYPE_UINT8, CHIRTypeKind::TYPE_UINT16})) {
        ret = irBuilder.CreateZExt(argVal->GetRawValue(), llvm::Type::getInt32Ty(cgMod.GetLLVMContext()));
    } else if (chirArgTy.IsBoolean()) {
        ret = irBuilder.CreateZExt(argVal->GetRawValue(), llvm::Type::getInt32Ty(cgMod.GetLLVMContext()));
    } else {
        return argVal;
    }
    CJC_NULLPTR_CHECK(ret);
    auto cgType = chirArgTy.IsFloat() ? CGType::GetFloat64CGType(cgMod) : CGType::GetInt32CGType(cgMod);
    return cgMod.CreateGhostCFuncArgValue(*ret, *cgType);
}

std::vector<CGValue*> CollectCFuncCallArgs(
    IRBuilder2& irBuilder, const CHIRApplyWrapper& apply, const CHIR::FuncType& chirFuncTy)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto chirArgs = apply.GetArgs();
    const size_t fixedParamCount = chirFuncTy.GetParamTypes().size();
    CJC_ASSERT(chirArgs.size() >= fixedParamCount);
    CJC_ASSERT(chirFuncTy.HasVarArg() || chirArgs.size() == fixedParamCount);

    std::vector<CGValue*> argsVal;
    argsVal.reserve(chirArgs.size());
    for (size_t i = 0; i < chirArgs.size(); ++i) {
        auto arg = chirArgs[i];
        if (IsZeroSizedTypeInC(cgMod, *arg->GetType())) {
            continue;
        }
        CGValue* argVal = cgMod | arg;
        if (chirFuncTy.HasVarArg() && i >= fixedParamCount) {
            argVal = HandleVarargTypePromotion(irBuilder, argVal);
        }
        argsVal.emplace_back(argVal);
    }
    return argsVal;
}

llvm::Value* HandleApplyCFunc(
    IRBuilder2& irBuilder, const CHIRApplyWrapper& apply, const CHIR::FuncType& chirFuncTy, const CGValue& callee)
{
    auto& cgMod = irBuilder.GetCGModule();
    auto argsVal = CollectCFuncCallArgs(irBuilder, apply, chirFuncTy);
    bool handleRet = cgMod.GetCGCFFI().ProcessInvocation(chirFuncTy, argsVal, irBuilder);
    auto actualCallee = UpdateCFuncCalleeAndArgs(irBuilder, chirFuncTy, callee.GetRawValue(), argsVal);
    auto chirRetTy = chirFuncTy.GetReturnType();
    CJC_ASSERT(actualCallee && chirRetTy);
    bool isSRet = !handleRet && chirRetTy->IsStruct() && !IsZeroSizedTypeInC(cgMod, *chirRetTy);
    auto callRet = CreateCFuncCallOrInvoke(irBuilder, *actualCallee, argsVal, *chirRetTy, isSRet);
    if (IsZeroSizedTypeInC(cgMod, *chirRetTy)) {
        return irBuilder.CreateEntryAlloca(
            *CGType::GetOrCreate(cgMod, chirRetTy), apply.GetCallee()->GetSrcCodeIdentifier() + ".ret");
    }
    if (!handleRet) {
        return callRet;
    }
    auto sret = irBuilder.CreateEntryAlloca(
        *CGType::GetOrCreate(cgMod, chirRetTy), apply.GetCallee()->GetSrcCodeIdentifier() + ".ret");
    return cgMod.GetCGCFFI().ProcessCallRet(*chirRetTy, *callRet, *sret, irBuilder);
}
#endif
} // namespace

llvm::Value* CodeGen::GenerateApply(IRBuilder2& irBuilder, const CHIRApplyWrapper& apply)
{
    irBuilder.SetCHIRExpr(&apply);
    irBuilder.EmitLocation(apply);
    auto& cgMod = irBuilder.GetCGModule();
    auto callee = cgMod | apply.GetCallee();
    CJC_ASSERT(apply.GetCallee()->GetType() && apply.GetCallee()->GetType()->IsFunc());

    auto chirFuncTy = StaticCast<const CHIR::FuncType*>(apply.GetCallee()->GetType());
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
    if (chirFuncTy->IsCFunc()) {
        return HandleApplyCFunc(irBuilder, apply, *chirFuncTy, *callee);
    }
#endif

    std::vector<CGValue*> argsVal;
    for (auto arg : apply.GetArgs()) {
        (void)argsVal.emplace_back(cgMod | arg);
    }

    auto funcType = static_cast<CGFunctionType*>(CGType::GetOrCreateWithNode(cgMod, apply.GetCallee()));
    auto funcPtrType = funcType->GetLLVMFunctionType()->getPointerTo();
    llvm::Value* calleeVal = callee->GetRawValue();
    if (!apply.GetCallee()->TestAttr(CHIR::Attribute::STATIC)) {
        if (IsStructOrExtendMethod(*apply.GetCallee()) &&
            argsVal[0]->GetRawValue()->getType()->getPointerAddressSpace() == 1U &&
            !cgMod.GetCGContext().GetBasePtrOf(**argsVal[0])) {
            auto wrapper = StaticCast<CGFunction*>(callee)->GetWrapperFunction();
            funcType = static_cast<CGFunctionType*>(CGType::GetOrCreateWithNode(cgMod, apply.GetCallee(), false));
            funcPtrType = wrapper->getType();
            calleeVal = wrapper;
        }
    }

    auto castedCallee = irBuilder.CreateBitCast(calleeVal, funcPtrType);
    bool isClosureCall = apply.GetCallee()->IsLocalVar();
    llvm::Value* thisTI = nullptr;
    if (apply.IsCalleeStatic()) {
        auto curCGFunc = irBuilder.GetInsertCGFunction();
        CJC_ASSERT(curCGFunc != nullptr);
        const auto& curCHIRFunc = StaticCast<const CHIR::Function&>(curCGFunc->GetOriginal());
        auto curCHIRFuncParentTy = curCHIRFunc.GetParentCustomTypeOrExtendedType();
        auto calleeFunc = DynamicCast<const CHIR::Function*>(apply.GetCallee());
        CJC_NULLPTR_CHECK(calleeFunc);
        auto calleeFuncParentTy = calleeFunc->GetParentCustomTypeOrExtendedType();
        auto curFunc = irBuilder.GetInsertFunction();
        CJC_ASSERT(curFunc != nullptr);
        auto explicitThis = apply.GetThisType();
        if (curCGFunc && curCGFunc->GetOriginal().TestAttr(CHIR::Attribute::STATIC) &&
            curCHIRFuncParentTy == calleeFuncParentTy && explicitThis && explicitThis->StripAllRefs()->IsThis()) {
            // use the param `thisTI` if we are in context of static func
            thisTI = curFunc->arg_end() - 1;
        } else if (curCHIRFuncParentTy && curCHIRFuncParentTy == calleeFuncParentTy &&
            curCHIRFuncParentTy->IsReferenceType() && explicitThis && explicitThis->StripAllRefs()->IsThis()) {
            // here we want to exclude those case where `this` param has no type info, but maybe the condition is
            // not correct if we are in context of a non-static func, then we can get the `thisTI` from the `this` param
            CJC_NULLPTR_CHECK(curCGFunc);
            CJC_NULLPTR_CHECK(curFunc);
            auto thisParam = curCGFunc->IsSRet() ? curFunc->arg_begin() + 1 : curFunc->arg_begin();
            thisTI = irBuilder.GetTypeInfoFromObject(thisParam, true);
        } else {
            thisTI = irBuilder.CreateBitCast(irBuilder.CreateTypeInfo(apply.GetThisType()),
                CGType::GetOrCreateTypeInfoPtrType(cgMod.GetLLVMContext()));
        }
        CJC_ASSERT(thisTI != nullptr);
    }
    return irBuilder.CreateCallOrInvoke(*funcType, castedCallee, argsVal, isClosureCall, thisTI);
}
