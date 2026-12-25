// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the class for determine the memory layout of Class/Interface.
 */

#include "CJNative/CGTypes/CGExtensionDef.h"

#include "Base/CGTypes/CGCustomType.h"
#include "Utils/CGUtils.h"
#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Value/Value.h"
#include <cstdint>
#include <set>

using namespace Cangjie;
using namespace CodeGen;

CGExtensionDef::CGExtensionDef(CGModule& cgMod, const CHIR::CustomTypeDef& chirDef)
    : cgMod(cgMod), cgCtx(cgMod.GetCGContext()), chirDef(chirDef)
{
    if (chirDef.GetCustomKind() == CHIR::CustomDefKind::TYPE_EXTEND) {
        targetType = StaticCast<CHIR::ExtendDef>(chirDef).GetExtendedType();
    } else {
        targetType = chirDef.GetType();
    }
    CJC_NULLPTR_CHECK(targetType);
    isForExternalType = IsExternalDefinedType(*targetType);
    typeMangle = GetTypeQualifiedName(*targetType);
}

namespace {
inline void HandleShortcutBranch(IRBuilder2& irBuilder, llvm::Value* condition, const std::string& prefix)
{
    auto [trueBB, falseBB] = Vec2Tuple<2>(
        irBuilder.CreateAndInsertBasicBlocks({GenNameForBB(prefix + "_true"), GenNameForBB(prefix + "_false")}));
    irBuilder.CreateCondBr(condition, trueBB, falseBB);
    irBuilder.SetInsertPoint(falseBB);
    irBuilder.CreateRet(irBuilder.getInt1(false));
    irBuilder.SetInsertPoint(trueBB);
}

/**
 * Runtime TypeInfo of a function type stores [return type, parameter types...], while CHIR stores
 * [parameter types..., return type]. The last CHIR argument therefore maps to runtime slot 0.
 */
size_t GetRuntimeFuncTypeArgIndex(size_t chirArgIdx, size_t chirArgNum)
{
    CJC_ASSERT(chirArgIdx < chirArgNum);
    return chirArgIdx + 1U == chirArgNum ? 0U : chirArgIdx + 1U;
}

/**
 * The source-generic comparison only proves that the runtime type uses the same type template,
 * it does not prove that the number of type arguments is the same: tuples of different arities
 * share Tuple.tt, and function types of different arities share Closure.tt/CFunc.tt. Validate
 * TYPEINFO_TYPE_ARGS_NUM before indexing the type-args array, otherwise a mismatched arity reads
 * past the type-args array or wrongly satisfies the extension where-condition.
 */
void CheckTypeArgNum(IRBuilder2& irBuilder, llvm::Value* typeInfo, llvm::Value* typeArgs,
    const CHIR::Type& chirType, const std::string& prefix)
{
    auto derefType = DeRef(chirType);
    CJC_ASSERT(derefType->IsFunc() || derefType->IsAutoEnvGenericBase() || derefType->IsTuple());
    // A closure class TypeInfo exposes its type arguments through the function TypeInfo.
    auto typeArgOwner = derefType->IsAutoEnvGenericBase()
        ? irBuilder.GetTypeInfoFromTiArray(typeArgs, 0U, prefix + "_fnTi")
        : typeInfo;
    auto typeInfoType = CGType::GetOrCreateTypeInfoType(irBuilder.GetLLVMContext());
    auto argNumPtr = irBuilder.CreateStructGEP(typeInfoType, typeArgOwner, static_cast<size_t>(TYPEINFO_TYPE_ARGS_NUM));
    auto runtimeArgNum = irBuilder.LLVMIRBuilder2::CreateLoad(irBuilder.getInt8Ty(), argNumPtr, prefix + "_argNum");
    auto expectedArgNum = irBuilder.getInt8(static_cast<uint64_t>(derefType->GetTypeArgs().size()));
    HandleShortcutBranch(irBuilder, irBuilder.CreateICmpEQ(runtimeArgNum, expectedArgNum), prefix + "_arity");
}

/**
 * Load the runtime TypeInfo of the `chirArgIdx`-th CHIR type argument of `parentType`.
 * `typeArgs` is the runtime TYPEINFO_TYPE_ARGS array of `parentType`.
 *
 * A closure class TypeInfo only records the function TypeInfo at typeArgs[0]
 * (see CGCustomType::GenTypeArgsOfTypeInfo), so the CHIR arguments of a closure type
 * are stored one level deeper, in the type args of that function TypeInfo.
 */
llvm::Value* LoadRuntimeTypeArgInfo(IRBuilder2& irBuilder, const CHIR::Type& parentType, llvm::Value* typeArgs,
    size_t chirArgIdx, const std::string& prefix)
{
    auto derefType = DeRef(parentType);
    auto argNum = derefType->GetTypeArgs().size();
    CJC_ASSERT(chirArgIdx < argNum);
    if (derefType->IsAutoEnvGenericBase()) {
        auto funcTi = irBuilder.GetTypeInfoFromTiArray(typeArgs, 0U, prefix + "_fnTi");
        auto funcTypeArgs = irBuilder.GetTypeArgsFromTypeInfo(funcTi);
        return irBuilder.GetTypeInfoFromTiArray(
            funcTypeArgs, GetRuntimeFuncTypeArgIndex(chirArgIdx, argNum), prefix + "_ti");
    }
    if (derefType->IsFunc()) {
        return irBuilder.GetTypeInfoFromTiArray(
            typeArgs, GetRuntimeFuncTypeArgIndex(chirArgIdx, argNum), prefix + "_ti");
    }
    return irBuilder.GetTypeInfoFromTiArray(typeArgs, chirArgIdx, prefix + "_ti");
}
} // namespace

llvm::Constant* CGExtensionDef::GetTargetType(CGModule& cgModule, const CHIR::Type& type)
{
    llvm::Constant* res{nullptr};
    auto cgType = CGType::GetOrCreate(cgModule, &type);
    if (cgType->IsDynamicGI()) {
        if (type.IsNominal()) {
            cgType = CGType::GetOrCreate(cgModule, StaticCast<CHIR::CustomType>(type).GetCustomTypeDef()->GetType());
        }
        res = cgType->GetOrCreateTypeTemplate();
    } else {
        res = cgType->GetOrCreateTypeInfo();
    }
    return llvm::ConstantExpr::getBitCast(res, llvm::Type::getInt8PtrTy(cgModule.GetLLVMContext()));
}

llvm::Value* CGExtensionDef::CreateTypeComparison(
    IRBuilder2& irBuilder, llvm::Value* typeInfo, const CHIR::Type& staticType, const std::string& prefix)
{
    auto derefType = DeRef(staticType);
    auto cgType = CGType::GetOrCreate(cgMod, derefType);
    if (cgType->IsConcrete()) {
        // For concrete type, determine equality based on the address.
        return irBuilder.CreateICmpEQ(typeInfo, cgType->GetOrCreateTypeInfo());
    } else if (cgType->IsStaticGI()) {
        // For StaticGI, determine equality through runtime API.
        return irBuilder.CallIntrinsicIsTypeEqualTo({typeInfo, cgType->GetOrCreateTypeInfo()});
    } else if (staticType.IsGeneric()) {
        // isSubtype(ki, Uppers); eg: T <: A<T> & I<T>
        auto& gt = StaticCast<CHIR::GenericType>(staticType);
        generatedGenerics[gt.ToString()].emplace_back(typeInfo);
        auto& uppers = gt.GetUpperBounds();
        std::vector<const CHIR::Type*> fixedUppers;
        for (auto upper : uppers) {
            derefType = DeRef(*upper);
            if (derefType->IsCType()) {
                continue;
            }
            (void)fixedUppers.emplace_back(derefType);
        }
        for (auto upper : fixedUppers) {
            pendingUpperBoundChecks.emplace_back(typeInfo, upper);
        }
        return irBuilder.getInt1(true);
    } else {
        // and(cmp(ki.template, ti.template), compare(ti.typeArgs, ki.typeArgs))
        auto typeInfoType = CGType::GetOrCreateTypeInfoType(cgMod.GetLLVMContext());
        auto realTypeTemplatePtr =
            irBuilder.CreateStructGEP(typeInfoType, typeInfo, static_cast<size_t>(TYPEINFO_SOURCE_GENERIC));
        auto realTypeTemplate =
            irBuilder.LLVMIRBuilder2::CreateLoad(irBuilder.getInt8PtrTy(), realTypeTemplatePtr, prefix + "_tt");
        auto typeCmp = irBuilder.CreateICmpEQ(realTypeTemplate, GetTargetType(cgMod, *derefType));
        HandleShortcutBranch(irBuilder, typeCmp, prefix + "_tt");
        auto typeInfosPtr = irBuilder.CreateStructGEP(typeInfoType, typeInfo, static_cast<size_t>(TYPEINFO_TYPE_ARGS));
        llvm::Value* typeInfos = irBuilder.LLVMIRBuilder2::CreateLoad(irBuilder.getInt8PtrTy(), typeInfosPtr);
        typeInfos = irBuilder.CreateBitCast(typeInfos, typeInfoType->getPointerTo()->getPointerTo());
        if (derefType->IsFunc() || derefType->IsAutoEnvGenericBase() || derefType->IsTuple()) {
            CheckTypeArgNum(irBuilder, typeInfo, typeInfos, *derefType, prefix);
        }
        return CreateCompareArgs(irBuilder, typeInfos, *derefType, prefix);
    }
}

llvm::Value* CGExtensionDef::CreateCompareArgs(IRBuilder2& irBuilder,
    llvm::Value* typeInfos, const CHIR::Type& typeWithArgs, const std::string& prefix)
{
    auto typeArgs = typeWithArgs.GetTypeArgs();
    auto argSize = typeArgs.size();
    llvm::Value* retVal = nullptr;
    for (size_t i = 0; i < argSize; ++i) {
        auto chirType = typeArgs[i];
        auto idxStr = prefix + "_" + std::to_string(i);
        auto ti = LoadRuntimeTypeArgInfo(irBuilder, typeWithArgs, typeInfos, i, idxStr);
        innerTypeMap.emplace(chirType, InnerTiInfo{ti, true});
        if (i == 0) {
            retVal = CreateTypeComparison(irBuilder, ti, *chirType, idxStr);
        } else {
            HandleShortcutBranch(irBuilder, retVal, idxStr);
            retVal = CreateTypeComparison(irBuilder, ti, *chirType, idxStr);
        }
    }
    return retVal;
}

llvm::Value* CGExtensionDef::CheckGenericParams(IRBuilder2& irBuilder, llvm::Value* retVal)
{
    for (auto it = generatedGenerics.begin(); it != generatedGenerics.end();) {
        it = it->second.size() <= 1 ? generatedGenerics.erase(it) : ++it;
    }
    if (generatedGenerics.empty()) {
        return retVal; // All generic type has 0 or 1 associated value.
    }
    llvm::Value* newRet = retVal;
    for (auto [_, values] : generatedGenerics) {
        CJC_ASSERT(!values.empty());
        for (size_t i = 0; i < values.size() - 1; ++i) {
            HandleShortcutBranch(irBuilder, newRet, "type_cs");
            newRet = irBuilder.CallIntrinsicIsTypeEqualTo({values[i], values[i + 1]});
        }
    }
    CJC_ASSERT(newRet != retVal); // Return value must be updated.
    return newRet;
}

bool CGExtensionDef::FoundGenericTypeAndCollectPath(
    const CHIR::Type& srcType, CHIR::GenericType& gt, std::vector<size_t>& path)
{
    if (&srcType == &gt) {
        return true;
    }
    auto typeArgs = DeRef(srcType)->GetTypeArgs();
    for (size_t i = 0; i < typeArgs.size(); ++i) {
        path.emplace_back(i);
        if (FoundGenericTypeAndCollectPath(*typeArgs[i], gt, path)) {
            return true;
        }
        path.pop_back();
    }
    return false;
}

llvm::Value* CGExtensionDef::GetTypeInfoWithPath(IRBuilder2& irBuilder, const CHIR::Type& type,
    llvm::Value* entryTypeArgs, std::queue<size_t>&& remainPath,
    std::unordered_map<const CHIR::Type*, InnerTiInfo>& innerTypeMap)
{
    auto curType = &type;
    auto typeArgs = entryTypeArgs;
    while (!remainPath.empty()) {
        auto idx = remainPath.front();
        remainPath.pop();
        auto nextType = DeRef(*curType)->GetTypeArgs()[idx];
        auto curTi = LoadRuntimeTypeArgInfo(irBuilder, *curType, typeArgs, idx, "path");
        // Also update 'innerTypeMap'.
        (void)innerTypeMap.emplace(nextType, InnerTiInfo{curTi, true});
        curType = nextType;
        if (!remainPath.empty()) {
            typeArgs = irBuilder.GetTypeArgsFromTypeInfo(curTi);
        }
    }
    return innerTypeMap.at(curType).value;
}

llvm::Value* CGExtensionDef::GetTypeInfoOfGeneric(IRBuilder2& irBuilder, CHIR::GenericType& gt)
{
    std::stack<std::pair<const CHIR::Type*, std::queue<size_t>>> candidates;
    std::queue<size_t> remainPath;
    const CHIR::Type* currentType = targetType;
    for (auto idx : gtAccessPathMap[&gt]) {
        remainPath.push(idx);
    }
    candidates.push(std::make_pair(currentType, remainPath));
    while (!remainPath.empty()) {
        auto idx = remainPath.front();
        remainPath.pop();
        auto argType = DeRef(*currentType)->GetTypeArgs()[idx];
        candidates.push(std::make_pair(argType, remainPath));
        currentType = DeRef(*argType);
    }
    while (!candidates.empty()) {
        auto [typeArg, remainPathQ] = candidates.top();
        candidates.pop();
        auto found = innerTypeMap.find(typeArg);
        if (found != innerTypeMap.end()) {
            auto typeArgs =
                found->second.isTypeInfo ? irBuilder.GetTypeArgsFromTypeInfo(found->second.value) : found->second.value;
            return GetTypeInfoWithPath(irBuilder, *typeArg, typeArgs, std::move(remainPathQ), innerTypeMap);
        }
    }
    InternalError("Failed to load generic type info for extended type '" + targetType->ToString() + "'");
    return nullptr;
}

void CGExtensionDef::CollectGenericParamIndicesMap()
{
    for (auto gt : chirDef.GetGenericTypeParams()) {
        auto ret = FoundGenericTypeAndCollectPath(*targetType, *gt, gtAccessPathMap[gt]);
        if (!ret) {
            InternalError("Generic type of extendDef '" + chirDef.GetIdentifier() + "' is not found in target type '" +
                targetType->ToString() + "'");
        }
    }
    /**
     * For 'extend<T, K> Array<Option<(T, K)>> where T <: Collection<K>'
     * 'typeInfos' is [typeinfo_of(Option<(T, K)>)]. We need to get 'K' from the map ('T' is not used in upperBound).
     */
    for (auto gt : chirDef.GetGenericTypeParams()) {
        genericParamsMap.emplace(
            gt, [gt, this](IRBuilder2& irBuilder) { return GetTypeInfoOfGeneric(irBuilder, *gt); });
    }
}

llvm::Constant* CGExtensionDef::GenerateWhereConditionFn()
{
    if (whereCondFn) {
        return whereCondFn;
    }
    auto& llvmCtx = cgMod.GetLLVMContext();
    // Function signature is: bool (uint32_t, TypeInfo*[]).
    std::vector<llvm::Type*> argTypes{
        llvm::Type::getInt32Ty(llvmCtx), CGType::GetOrCreateTypeInfoPtrType(llvmCtx)->getPointerTo()};
    llvm::FunctionType* whereCondFnType = llvm::FunctionType::get(llvm::Type::getInt1Ty(llvmCtx), argTypes, false);

    auto needGenerateFnForGenericType = [this]() {
        // Upper bounds require runtime checks. Without upper bounds, distinct generic parameters
        // impose no constraint on the target type arguments, regardless of their declaration order.
        // A type extension with repeated parameters or any type argument that is not a bare generic parameter
        // still needs a predicate.
        std::vector<CHIR::Type*> genericTypes;
        for (auto gt : chirDef.GetGenericTypeParams()) {
            if (!gt->GetUpperBounds().empty()) {
                return true;
            }
            genericTypes.emplace_back(gt);
        }
        // A repeated generic type argument (e.g. D<W, W>) constrains the runtime type arguments to be equal,
        // so the where-condition must be generated even though every type argument is generic.
        bool isAllTypeArgsGenericDistinct = true;
        std::set<const CHIR::Type*> seenGenericArgs;
        for (auto typeArg : targetType->GetTypeArgs()) {
            if (!typeArg->IsGeneric() || !seenGenericArgs.insert(typeArg).second) {
                isAllTypeArgsGenericDistinct = false;
                break;
            }
        }
        return !isAllTypeArgsGenericDistinct && chirDef.GetCustomKind() == CHIR::CustomDefKind::TYPE_EXTEND &&
            genericTypes != targetType->GetTypeArgs();
    };
    auto i8PtrTy = llvm::Type::getInt8PtrTy(llvmCtx);
    auto targetCGType = CGType::GetOrCreate(cgMod, targetType);
    if (!targetCGType->IsDynamicGI() || !needGenerateFnForGenericType()) {
        return llvm::Constant::getNullValue(i8PtrTy);
    }
    auto funcName = extendDefName + "_cs";
    if (auto cs = cgMod.GetLLVMModule()->getFunction(funcName)) {
        return llvm::ConstantExpr::getBitCast(cs, i8PtrTy);
    }
    auto fn = llvm::Function::Create(whereCondFnType, llvm::Function::PrivateLinkage, funcName, cgMod.GetLLVMModule());
    fn->addFnAttr("native-interface-fn");
    fn->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    auto entryBB = llvm::BasicBlock::Create(llvmCtx, "entry", fn);
    IRBuilder2 irBuilder(cgMod, entryBB);
    auto typeInfos = fn->getArg(1); // Parameter with index 1 is an array of typeinfo.
    innerTypeMap.emplace(targetType, InnerTiInfo{typeInfos, false});
    auto derefTargetType = DeRef(*targetType);
    llvm::Value* retVal = CreateCompareArgs(irBuilder, typeInfos, *derefTargetType);
    for (auto& [argTypeInfo, upperBound] : pendingUpperBoundChecks) {
        HandleShortcutBranch(irBuilder, retVal, "upper_bound");
        auto upperBoundTypeInfo = irBuilder.CreateTypeInfo(*upperBound, genericParamsMap, false);
        retVal = irBuilder.CallIntrinsicIsSubtype({argTypeInfo, upperBoundTypeInfo});
    }
    pendingUpperBoundChecks.clear();
    retVal = CheckGenericParams(irBuilder, retVal);
    irBuilder.CreateRet(retVal);
    innerTypeMap.clear();
    whereCondFn = llvm::ConstantExpr::getBitCast(fn, i8PtrTy);
    return whereCondFn;
}

llvm::Constant* CGExtensionDef::GenerateOuterTi(const CHIR::VirtualMethodInfo& funcInfo)
{
    auto& llvmCtx = cgMod.GetLLVMContext();
    if (funcInfo.GetVirtualMethod()->IsPureAbstract()) {
        return llvm::ConstantExpr::getIntToPtr(
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(llvmCtx), 0x1), llvm::Type::getInt8PtrTy(llvmCtx));
    }
    auto parentType = DeRef(*funcInfo.GetInstParentType());
    if (parentType->GetTypeArgs().empty()) {
        // If `parentType` has no type arguments, it will not be accessed in the function, meaning
        // the value of `outerTypeinfo` is unimportant and can be filled with any data. To reduce
        // relocation, we choose to fill it with 0x1 instead of a TypeInfo pointer.
        return llvm::ConstantExpr::getIntToPtr(
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(llvmCtx), 0x1), llvm::Type::getInt8PtrTy(llvmCtx));
    }
    auto outerTi = CGType::GetOrCreate(cgMod, parentType)->GetOrCreateTypeInfo();
    return llvm::ConstantExpr::getBitCast(outerTi, llvm::Type::getInt8PtrTy(llvmCtx));
}

llvm::Constant* CGExtensionDef::GenerateOuterTiFn(const CHIR::VirtualMethodInfo& funcInfo)
{
    auto& llvmCtx = cgMod.GetLLVMContext();
    if (funcInfo.GetVirtualMethod()->IsPureAbstract()) {
        return llvm::ConstantPointerNull::get(llvm::Type::getInt8PtrTy(llvmCtx));
    }

    auto fnName = extendDefName + "_" + funcInfo.GetVirtualMethod()->GetIdentifierWithoutPrefix() + "_GetOuterTiFn";
    auto getOuterTiFn = cgMod.GetLLVMModule()->getFunction(fnName);
    if (!getOuterTiFn) {
        auto typeInfoPtrType = CGType::GetOrCreateTypeInfoPtrType(llvmCtx);
        llvm::FunctionType* getOuterTiFnType = llvm::FunctionType::get(typeInfoPtrType, {typeInfoPtrType}, false);
        getOuterTiFn =
            llvm::Function::Create(getOuterTiFnType, llvm::Function::PrivateLinkage, fnName, cgMod.GetLLVMModule());
        getOuterTiFn->addFnAttr("native-interface-fn");
        getOuterTiFn->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        auto entryBB = llvm::BasicBlock::Create(llvmCtx, "entry", getOuterTiFn);
        IRBuilder2 irBuilder(cgMod, entryBB);
        innerTypeMap.emplace(targetType, InnerTiInfo{getOuterTiFn->getArg(0), true});
        auto parentType = DeRef(*funcInfo.GetInstParentType());
        auto outerTi = irBuilder.CreateTypeInfo(*parentType, genericParamsMap, false);
        innerTypeMap.clear();
        irBuilder.CreateRet(irBuilder.CreateBitCast(outerTi, typeInfoPtrType));
    }
    return llvm::ConstantExpr::getBitCast(getOuterTiFn, llvm::Type::getInt8PtrTy(llvmCtx));
}

llvm::Constant* CGExtensionDef::GenerateFuncTableForType(
    const CHIR::ClassType& inheritedType, const CHIR::VTableInType& vtableInType)
{
    auto& llvmCtx = cgMod.GetLLVMContext();
    auto i8PtrType = llvm::Type::getInt8PtrTy(llvmCtx);
    if (vtableInType.IsEmpty()) {
        return llvm::Constant::getNullValue(i8PtrType);
    }

    auto funcTableSize = vtableInType.GetMethodNum();
    CJC_ASSERT(funcTableSize != 0);
    auto tableType = llvm::ArrayType::get(i8PtrType, 2 * funcTableSize);
    auto funcTableGV =
        llvm::cast<llvm::GlobalVariable>(cgMod.GetLLVMModule()->getOrInsertGlobal(extendDefName + ".ft", tableType));
    if (funcTableGV->hasInitializer()) {
        return llvm::ConstantExpr::getBitCast(funcTableGV, i8PtrType);
    }
    funcTableGV->setLinkage(llvm::GlobalVariable::PrivateLinkage);
    std::vector<llvm::Constant*> funcTable(2 * funcTableSize);
    for (size_t i = 0; i < funcTableSize; ++i) {
        const auto& funcInfo = vtableInType.GetVirtualMethods()[i];
        auto method = funcInfo.GetVirtualMethod();
        if (!method->IsPureAbstract()) {
            auto function = cgMod.GetOrInsertCGFunction(method)->GetRawFunction();
            funcTable[i] = llvm::ConstantExpr::getBitCast(function, i8PtrType);
        } else {
            funcTable[i] = llvm::ConstantPointerNull::get(i8PtrType);
        }
        funcTable[funcTableSize + i] = targetType->GetTypeArgs().empty() ? GenerateOuterTi(funcInfo)
                                                                         : GenerateOuterTiFn(funcInfo);
    }

    funcTableGV->setInitializer(llvm::ConstantArray::get(tableType, funcTable));
    funcTableGV->addAttribute(CJED_FUNC_TABLE_ATTR);
    return llvm::ConstantExpr::getBitCast(funcTableGV, i8PtrType);
}

std::pair<llvm::Constant*, bool> CGExtensionDef::GenerateInterfaceFn(const CHIR::ClassType& inheritedType)
{
    CJC_ASSERT(!inheritedType.IsGeneric());
    auto& llvmCtx = cgMod.GetLLVMContext();
    auto i8PtrTy = llvm::Type::getInt8PtrTy(llvmCtx);
    if (auto cgType = CGType::GetOrCreate(cgMod, &inheritedType); cgType && !cgType->IsDynamicGI()) {
        auto ti = cgType->GetOrCreateTypeInfo();
        return {llvm::ConstantExpr::getBitCast(ti, i8PtrTy), true};
    }

    std::vector<llvm::Type*> argTypes{
        llvm::Type::getInt32Ty(llvmCtx), CGType::GetOrCreateTypeInfoPtrType(llvmCtx)->getPointerTo()};
    llvm::FunctionType* interfaceFnType = llvm::FunctionType::get(i8PtrTy, argTypes, false);

    std::string funcName = extendDefName + "_iFn";
    if (auto iFn = cgMod.GetLLVMModule()->getFunction(funcName)) {
        return {llvm::ConstantExpr::getBitCast(iFn, i8PtrTy), false};
    }
    llvm::Function* interfaceFn =
        llvm::Function::Create(interfaceFnType, llvm::Function::PrivateLinkage, funcName, cgMod.GetLLVMModule());
    interfaceFn->addFnAttr("native-interface-fn");
    interfaceFn->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    auto entryBB = llvm::BasicBlock::Create(llvmCtx, "entry", interfaceFn);
    // Parameter with index 1 is an array of typeinfo.
    innerTypeMap.emplace(targetType, InnerTiInfo{interfaceFn->getArg(1), false});
    IRBuilder2 irBuilder(cgMod, entryBB);
    auto derefType = DeRef(inheritedType);
    llvm::Value* ti = irBuilder.CreateTypeInfo(*derefType, genericParamsMap, false);
    innerTypeMap.clear();
    llvm::Value* retVal = irBuilder.CreateBitCast(ti, i8PtrTy);
    irBuilder.CreateRet(retVal);
    return {llvm::ConstantExpr::getBitCast(interfaceFn, i8PtrTy), false};
}

std::vector<llvm::Constant*> CGExtensionDef::GetEmptyExtensionDefContent(CGModule& cgMod, const CHIR::Type& targetType)
{
    auto& llvmCtx = cgMod.GetLLVMContext();
    auto i8NullVal = llvm::ConstantInt::getNullValue(llvm::Type::getInt8Ty(llvmCtx));
    auto i16NullVal = llvm::ConstantInt::getNullValue(llvm::Type::getInt16Ty(llvmCtx));
    auto i8PtrNullVal = llvm::ConstantInt::getNullValue(llvm::Type::getInt8PtrTy(llvmCtx));
    std::vector<llvm::Constant*> defConstants(static_cast<unsigned>(EXTENSION_DEF_FIELDS_NUM));
    defConstants[static_cast<size_t>(IS_INTERFACE_TI)] = i8NullVal;
    defConstants[static_cast<size_t>(INTERFACE_FN_OR_INTERFACE_TI)] = i8PtrNullVal;
    defConstants[static_cast<size_t>(WHERE_CONDITION_FN)] = i8PtrNullVal;
    defConstants[static_cast<size_t>(FUNC_TABLE)] = i8PtrNullVal;
    defConstants[static_cast<size_t>(FUNC_TABLE_SIZE)] = i16NullVal;
    defConstants[static_cast<size_t>(TARGET_TYPE)] = GetTargetType(cgMod, targetType);
    auto cgType = CGType::GetOrCreate(cgMod, &targetType);
    auto i32Ty = llvm::Type::getInt32Ty(llvmCtx);
    defConstants[static_cast<size_t>(TYPE_PARAM_COUNT)] =
        llvm::ConstantInt::get(i32Ty, cgType->IsDynamicGI() ? targetType.GetTypeArgs().size() : 0U);

    return defConstants;
}

bool CGExtensionDef::CreateExtensionDefForType(CGModule& cgMod, const std::string& extensionDefName,
    const std::vector<llvm::Constant*>& content, const CHIR::ClassType& inheritedType, bool isForExternalType)
{
    auto& llvmCtx = cgMod.GetLLVMContext();
    auto extensionDefType = CGType::GetOrCreateExtensionDefType(llvmCtx);
    auto extensionDef =
        llvm::cast<llvm::GlobalVariable>(cgMod.GetLLVMModule()->getOrInsertGlobal(extensionDefName, extensionDefType));
    CJC_ASSERT(extensionDef);
    if (extensionDef->hasInitializer()) {
        return false;
    }
    extensionDef->setLinkage(llvm::GlobalValue::PrivateLinkage);
    extensionDef->setInitializer(llvm::ConstantStruct::get(extensionDefType, content));
    extensionDef->addAttribute(GC_MTABLE_ATTR);
    extensionDef->setMetadata("inheritedType",
        llvm::MDTuple::get(llvmCtx, UnwindGenericRelateType(llvmCtx, inheritedType)));
    if (isForExternalType) {
        cgMod.AddExternalExtensionDef(extensionDef);
    } else {
        cgMod.AddNonExternalExtensionDef(extensionDef);
    }
    return true;
}

bool CGExtensionDef::CreateExtensionDefForType(const CHIR::ClassType& inheritedType)
{
    auto vTable = chirDef.GetDefVTable().GetExpectedTypeVTable(inheritedType);
    auto funcTableSize = vTable.IsEmpty() ? 0 : vTable.GetMethodNum();
    if (funcTableSize == 0 && inheritedType.GetClassDef()->IsInterface() && &inheritedType == targetType) {
        return false;
    }

    // 'inheritedType' may be instantiated type
    extendDefName = typeMangle + "_ed_" + GetTypeQualifiedName(inheritedType);
    auto content = GetEmptyExtensionDefContent(cgMod, *targetType);
    auto [iFnOrTi, isTi] = GenerateInterfaceFn(inheritedType);
    content[static_cast<size_t>(INTERFACE_FN_OR_INTERFACE_TI)] = iFnOrTi;
    content[static_cast<size_t>(IS_INTERFACE_TI)] =
        llvm::ConstantInt::get(llvm::Type::getInt8Ty(cgCtx.GetLLVMContext()), static_cast<uint8_t>(isTi));
    // "the lowest bit is 1" means funcTable has outerTypeInfos besides vfuncPtrs.
    // outerTypeInfos are designed to optimize runtime performance.
    uint8_t flag = 0b00000001;
    // "the highest bit is 1" means inheritedType is the direct super type of targetType.
    // It is designed to optimize runtime performance.
    flag |= inheritedType.IsDirectSuperTypeOf(*targetType, cgCtx.GetCHIRBuilder()) ? 0b10000000 : 0b00000000;
    if (targetType->IsCustomType()) {
        const auto& name1 = StaticCast<CHIR::CustomType>(targetType)->GetCustomTypeDef()->GetPackageName();
        const auto& name2 = inheritedType.GetClassDef()->GetPackageName();
        if (Utils::IsSameRootPackage(name1, name2)) {
            // "the 2nd and 3rd bits are 11" means inheritedType and targetType are within the same root package,
            // so there is no need for the runtime to refresh the funcTable. It is designed to optimize runtime
            // performance.
            flag |= 0b00000110;
        }
    }
    content[static_cast<size_t>(FLAG)] = llvm::ConstantInt::get(llvm::Type::getInt8Ty(cgCtx.GetLLVMContext()), flag);
    content[static_cast<size_t>(WHERE_CONDITION_FN)] = GenerateWhereConditionFn();
    content[static_cast<size_t>(FUNC_TABLE)] = GenerateFuncTableForType(inheritedType, vTable);
    content[static_cast<size_t>(FUNC_TABLE_SIZE)] =
        llvm::ConstantInt::get(llvm::Type::getInt16Ty(cgCtx.GetLLVMContext()), funcTableSize);

    return CreateExtensionDefForType(cgMod, extendDefName, content, inheritedType, isForExternalType);
}

namespace {
bool HasGenericConstraints(const CHIR::ExtendDef& extendDef)
{
    for (auto genericParam : extendDef.GetGenericTypeParams()) {
        if (!genericParam->GetUpperBounds().empty()) {
            return true;
        }
    }
    return false;
}

void GetOrderedParentTypesRecusively(
    CHIR::ClassType& type, std::list<const CHIR::ClassType*>& parents, CHIR::CHIRBuilder& builder)
{
    if (auto superClass = type.GetSuperClassTy(&builder)) {
        parents.emplace_front(superClass);
        GetOrderedParentTypesRecusively(*superClass, parents, builder);
    }

    auto classDef = type.GetClassDef();
    auto [res, replaceTable] = classDef->GetType()->CalculateGenericTyMapping(type);
    CJC_ASSERT(res);
    // A subclass also inherits the interface extensions declared on its parent classes.
    // Extensions with generic constraints are intentionally left out of this traversal.
    for (auto extendDef : classDef->GetExtends()) {
        if (HasGenericConstraints(*extendDef)) {
            continue;
        }
        auto [matched, extendReplaceTable] = extendDef->GetExtendedType()->CalculateGenericTyMapping(type);
        if (!matched) {
            continue;
        }
        for (auto interfaceTy : extendDef->GetImplementedInterfaceTys()) {
            auto instType = StaticCast<CHIR::ClassType*>(
                ReplaceRawGenericArgType(*interfaceTy, extendReplaceTable, builder));
            if (std::find(parents.begin(), parents.end(), instType) != parents.end()) {
                continue;
            }
            parents.emplace_back(instType);
            GetOrderedParentTypesRecusively(*instType, parents, builder);
        }
    }
    for (auto ty : classDef->GetImplementedInterfaceTys()) {
        auto instType = StaticCast<CHIR::ClassType*>(ReplaceRawGenericArgType(*ty, replaceTable, builder));
        if (std::find(parents.begin(), parents.end(), instType) != parents.end()) {
            continue;
        }
        parents.emplace_back(instType);
        GetOrderedParentTypesRecusively(*instType, parents, builder);
    }
}

/** @brief the order is {grandparent class, parent class, sub class ... , interface1, interface2, ... interfaceN}
 *  all classes are front of all interfaces, and parent class must be front of sub class
 *  but we don't care about the order of interfaces
 */
void GetOrderedParentTypesRecusively(
    const CHIR::CustomTypeDef& def, std::list<const CHIR::ClassType*>& parents, CHIR::CHIRBuilder& builder)
{
    if (auto classDef = DynamicCast<const CHIR::ClassDef*>(&def)) {
        if (auto superClass = classDef->GetSuperClassTy()) {
            parents.emplace_front(superClass);
            GetOrderedParentTypesRecusively(*superClass, parents, builder);
        }
    }
    for (auto interface : def.GetImplementedInterfaceTys()) {
        if (std::find(parents.begin(), parents.end(), interface) != parents.end()) {
            continue;
        }
        parents.emplace_back(interface);
        if (def.TestAttr(CHIR::Attribute::COMPILER_ADD) && def.IsExtend()) {
            continue;
        }
        GetOrderedParentTypesRecusively(*interface, parents, builder);
    }
}
} // namespace

std::pair<uint32_t, std::vector<std::pair<const CHIR::Type*, const CHIR::Type*>>> CGExtensionDef::Emit()
{
    uint32_t extensionDefsNum = 0U;
    if (!chirDef.TestAttr(CHIR::Attribute::IMPORTED) && !chirDef.TestAttr(CHIR::Attribute::GENERIC_INSTANTIATED)) {
        CollectGenericParamIndicesMap();
        std::list<const CHIR::ClassType*> orderedInheritedTypes;
        if (chirDef.GetCustomKind() == CHIR::CustomDefKind::TYPE_CLASS) {
            orderedInheritedTypes.push_back(StaticCast<CHIR::ClassType>(targetType));
        }
        CHIR::CHIRBuilder& chirBuilder = cgMod.GetCGContext().GetCHIRBuilder();
        GetOrderedParentTypesRecusively(chirDef, orderedInheritedTypes, chirBuilder);
        for (auto iTy : orderedInheritedTypes) {
            if (iTy->IsAny()) {
                continue;
            }
            if (CreateExtensionDefForType(*iTy)) {
                ++extensionDefsNum;
                if (iTy->GetClassDef()->IsInterface()) {
                    extendInterfaces.emplace_back(iTy, chirDef.IsExtend() ? targetType : nullptr);
                }
            }
        }
    }
    for (auto extend : chirDef.GetExtends()) {
        auto rst = CGExtensionDef(cgMod, *extend).Emit();
        extensionDefsNum += rst.first;
        auto tt = rst.second;
        extendInterfaces.insert(extendInterfaces.end(), tt.begin(), tt.end());
    }
    if (!isForExternalType && extensionDefsNum != 0) {
        auto totalExtensionDefsNum = cgMod.GetNonExternalExtensionDefsNum();
        CJC_ASSERT(totalExtensionDefsNum >= extensionDefsNum);
        startIdxOfNonExternalExtensionDef = totalExtensionDefsNum - extensionDefsNum;
        auto targetDefType = targetType->IsNominal()
            ? static_cast<const CHIR::CustomType*>(targetType)->GetCustomTypeDef()->GetType()
            : targetType;
        CGType::GetOrCreate(cgMod, targetDefType)->SetCGExtensionDef(this);
    }
    return {extensionDefsNum, extendInterfaces};
}
