// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/GenerateVTable/WrapMutFunc.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/IR/Type/ExtendDef.h"
#include "cangjie/CHIR/Utils/UserDefinedType.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/Utils/FileUtil.h"
#include "cangjie/Mangle/CHIRManglingUtils.h"

using namespace Cangjie::CHIR;
using namespace Cangjie;

namespace {
std::unordered_map<const GenericType*, Type*> CollectReplaceTable(
    const Function& rawFunc, const Type& instParentType)
{
    auto parentType = rawFunc.GetParentCustomTypeOrExtendedType();
    CJC_NULLPTR_CHECK(parentType);
    auto [matched, replaceTable] = parentType->CalculateGenericTyMapping(instParentType);
    CJC_ASSERT(matched);
    return replaceTable;
}

std::vector<GenericType*> CreateWrapperFuncGenericParams(Function& rawFunc, const std::string& funcIdentifier,
    std::unordered_map<const GenericType*, Type*>& replaceTable, CHIRBuilder& builder)
{
    std::vector<GenericType*> wrapperGenericParams;
    auto rawFuncGenericParams = rawFunc.GetGenericTypeParams();
    wrapperGenericParams.reserve(rawFuncGenericParams.size());
    for (size_t i = 0; i < rawFuncGenericParams.size(); ++i) {
        auto srcIdentifier = "fT" + std::to_string(i);
        auto tyIdentifier = funcIdentifier + '_' + srcIdentifier;
        auto wrapperGenericParam = builder.GetType<GenericType>(tyIdentifier, srcIdentifier);
        wrapperGenericParams.emplace_back(wrapperGenericParam);
        replaceTable[rawFuncGenericParams[i]] = wrapperGenericParam;
    }
    for (size_t i = 0; i < wrapperGenericParams.size(); ++i) {
        std::vector<Type*> newUpperBounds;
        for (auto ty : rawFuncGenericParams[i]->GetUpperBounds()) {
            newUpperBounds.emplace_back(ReplaceRawGenericArgType(*ty, replaceTable, builder));
        }
        wrapperGenericParams[i]->SetUpperBounds(newUpperBounds);
    }
    return wrapperGenericParams;
}
} // namespace

Function* WrapMutFunc::CreateMutFuncWrapper(
    Function& rawFunc, CustomTypeDef& curDef, ClassType& srcClassTy, const Type& instParentType)
{
    // The vtable records the implementation's exact instance, including for sibling interfaces.
    auto replaceTable = CollectReplaceTable(rawFunc, instParentType);
    auto funcIdentifier = CHIRMangling::GenerateVirtualFuncMangleName(&rawFunc, curDef, &srcClassTy, false);
    // Split overflow entries share one user-defined method and one forwarding wrapper.
    if (auto it = wrapperFuncs.find(funcIdentifier); it != wrapperFuncs.end()) {
        return it->second;
    }
    auto wrapperGenericParams = CreateWrapperFuncGenericParams(rawFunc, funcIdentifier, replaceTable, builder);

    auto instFuncTy = StaticCast<FuncType*>(ReplaceRawGenericArgType(*rawFunc.GetFuncType(), replaceTable, builder));
    auto wrapperParamsTy = instFuncTy->GetParamTypes();
    auto parentDefType = curDef.GetType();
    wrapperParamsTy[0] = builder.GetType<RefType>(parentDefType);
    auto retTy = instFuncTy->GetReturnType();
    auto wrapperFuncTy = builder.GetType<FuncType>(wrapperParamsTy, retTy);

    auto pkgName = curDef.GetPackageName();
    auto func = builder.CreateFunction(wrapperFuncTy, funcIdentifier, "", "", pkgName, wrapperGenericParams);
    wrapperFuncs.emplace(funcIdentifier, func);

    func->Set<WrappedRawMethod>(&rawFunc);
    func->AppendAttributeInfo(rawFunc.GetAttributeInfo());
    // A forwarding wrapper executes in its caller's region.
    func->EnableAttr(Attribute::EXCLAVE);
    func->DisableAttr(Attribute::VIRTUAL);
    func->EnableAttr(Attribute::NO_REFLECT_INFO);
    curDef.AddMethod(func);

    if (curDef.TestAttr(Attribute::IMPORTED)) {
        func->EnableAttr(Attribute::IMPORTED);
        return func;
    }

    func->DisableAttr(Attribute::IMPORTED);
    // create the func body
    BlockGroup* body = builder.CreateBlockGroup(*func);
    func->InitBody(*body);

    std::vector<Value*> args;
    for (auto paramTy : wrapperParamsTy) {
        args.emplace_back(builder.CreateParameter(paramTy, INVALID_LOCATION, *func));
    }

    auto entry = builder.CreateBlock(body);
    body->SetEntryBlock(entry);
    auto ret =
        Cangjie::CHIR::CreateAndAppendExpression<Allocate>(builder, builder.GetType<RefType>(retTy), retTy, entry);
    func->SetReturnValue(*ret->GetResult());

    auto firstArgType = instFuncTy->GetParamType(0);
    auto [castedArg0, castedArg0Exprs] =
        Cangjie::CHIR::TypeCastOrBoxIfNeeded(*args[0], *firstArgType, builder, *entry, INVALID_LOCATION);
    entry->AppendExpressions(castedArg0Exprs);
    args[0] = castedArg0;

    std::vector<Type*> instArgTypes;
    instArgTypes.reserve(wrapperGenericParams.size());
    for (auto wrapperGenericParam : wrapperGenericParams) {
        instArgTypes.emplace_back(wrapperGenericParam);
    }
    auto apply = Cangjie::CHIR::CreateAndAppendExpression<Apply>(builder, retTy, &rawFunc, FuncCallContext{
        .args = args,
        .instTypeArgs = instArgTypes,
        .thisType = curDef.GetType()}, entry);
    Cangjie::CHIR::CreateAndAppendExpression<Store>(
        builder, builder.GetUnitTy(), apply->GetResult(), func->GetReturnValue(), entry);

    entry->AppendExpression(builder.CreateTerminator<Exit>(entry));
    return func;
}

void WrapMutFunc::Run(CustomTypeDef& customTypeDef)
{
    Type* structTy = nullptr;
    if (customTypeDef.GetCustomKind() == CustomDefKind::TYPE_EXTEND &&
        StaticCast<ExtendDef>(customTypeDef).GetExtendedType()->IsStruct()) {
        structTy = StaticCast<ExtendDef>(customTypeDef).GetExtendedType();
    } else if (customTypeDef.GetCustomKind() == CustomDefKind::TYPE_STRUCT &&
        StaticCast<StructDef>(customTypeDef).GetImplementedInterfacesNum() > 0) {
        structTy = customTypeDef.GetType();
    }
    if (!structTy) {
        return;
    }
    for (auto& vtableIt : customTypeDef.GetDefVTable().GetTypeVTables()) {
        const auto& methods = vtableIt.GetVirtualMethods();
        for (size_t offset = 0; offset < methods.size(); ++offset) {
            const auto& methodInfo = methods[offset];
            if (methodInfo.GetVirtualMethod()->IsPureAbstract()) {
                continue;
            }
            auto rawFunc = methodInfo.GetVirtualMethod();
            while (auto base = rawFunc->Get<WrappedRawMethod>()) {
                rawFunc = base;
            }
            if (!rawFunc->TestAttr(Attribute::MUT) || rawFunc->GetParentCustomTypeDef() == &customTypeDef) {
                continue;
            }
            if (auto ex = DynamicCast<ExtendDef*>(&customTypeDef);
                ex && ex->GetExtendedCustomTypeDef() == rawFunc->GetParentCustomTypeDef()) {
                continue;
            }
            auto wrapper = CreateMutFuncWrapper(
                *rawFunc, customTypeDef, *vtableIt.GetSrcParentType(), *methodInfo.GetInstParentType());
            // Register every slot, including overflow aliases sharing an existing wrapper.
            wrappers.emplace(std::make_tuple(&customTypeDef, vtableIt.GetSrcParentType(), offset), wrapper);
        }
    }
}

WrapMutFunc::WrapMutFunc(CHIRBuilder& b) : builder(b)
{
}

WrapMutFunc::WrapperMap&& WrapMutFunc::GetWrappers()
{
    return std::move(wrappers);
}
