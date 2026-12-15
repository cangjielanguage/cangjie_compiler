// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/GenerateVTable/WrapVirtualFunc.h"

#include "cangjie/CHIR/IR/CHIRBuilder.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/CHIR/AST2CHIR/Utils.h"
#include "cangjie/Mangle/CHIRManglingUtils.h"

using namespace Cangjie;
using namespace Cangjie::CHIR;

namespace {
bool FuncTypeMatch(const FuncType& parentFuncType, const FuncType& curFuncType)
{
    auto parentFuncParamTypes = parentFuncType.GetParamTypes();
    auto curFuncParamTypes = curFuncType.GetParamTypes();
    CJC_ASSERT(parentFuncParamTypes.size() == curFuncParamTypes.size());
    for (size_t i = 0; i < parentFuncParamTypes.size(); ++i) {
        if (!VirMethodParamTypeIsMatched(*parentFuncParamTypes[i], *curFuncParamTypes[i])) {
            return false;
        }
    }
    return VirMethodReturnTypeIsMatched(*parentFuncType.GetReturnType(), *curFuncType.GetReturnType());
}

bool JudgeIfNeedVirtualWrapper(
    const VirtualMethodInfo& parentFuncInfo, const Function& virtualFunc, const Type& selfTy, CHIRBuilder& builder)
{
    /** if struct and enum inherit interface, for non-static function, wrapper func is needed
     *  because `this` in struct is value type, and in interface is ref type
     *  but for static function, we need to follow rules below
     */
    if (!selfTy.IsReferenceType() && !virtualFunc.TestAttr(Attribute::STATIC)) {
        return true;
    }
    /*  there are two cases which need to wrap virtual function:
     *  case 1:
     *  this case is a little complex, the following 4 conditions must be satisfied:
     *    a. one class inherit two different interfaces, these two interfaces don't have parent-child relationship
     *    b. these two interfaces have the same method, one is abstract but the other is not.
     *    c. the interface which its method has default implementation has generic type parameter.
     *    d. this sub class doesn't override the method in the interface.
     *     e.g:
     *     interface I1    { func foo(): Unit }
     *     interface I2<T> { func foo() {}    }
     *     class A <: I1 & I2<Bool> {}
     *  case 2:
     *  one class inherit another class, there is an open method in the parent class and the sub class override
     *  this method. But the two methods' parameter types are different.
     *     e.g:
     *     open class A<T> {
     *         public open func foo(a: T) {}
     *     }
     *     class B <: A<Bool> {
     *         public func foo(a: Bool) {}
     *     }
    */
    // case 1
    auto funcParentType = virtualFunc.GetParentCustomTypeDef()->GetType();
    if (funcParentType != &selfTy && funcParentType->IsGenericRelated() &&
        !funcParentType->IsEqualOrSubTypeOf(*parentFuncInfo.GetInstParentType(), builder)) {
        return true;
    }
    // case 2
    auto parentFuncType = parentFuncInfo.GetOriginalFuncType();
    return !FuncTypeMatch(*parentFuncType, *virtualFunc.GetFuncType());
}

// maybe we can not deserialize virutal wrapper function, because it's not in source code
void TryDeleteVirtuallWrapperFunc(CustomTypeDef& customTypeDef, Function& finalFunc, CHIRBuilder& builder)
{
    if (!customTypeDef.TestAttr(Attribute::SPECIFIC)) {
        return;
    }
    if (!finalFunc.TestAttr(Attribute::FINAL)) {
        return;
    }
    for (auto method : customTypeDef.GetMethods()) {
        if (!method->TestAttr(Attribute::DESERIALIZED) || !method->TestAttr(Attribute::VIRTUAL)) {
            continue;
        }
        if (finalFunc.Get<WrappedRawMethod>()->GetSrcCodeIdentifier() !=
            method->Get<WrappedRawMethod>()->GetSrcCodeIdentifier()) {
            continue;
        }
        if (finalFunc.GetFuncType()->IsEqualOrSubTypeOf(*method->GetFuncType(), builder)) {
            method->Function::DestroySelf();
            return;
        }
    }
}
} // namespace

WrapVirtualFunc::WrapVirtualFunc(CHIRBuilder& builder,
    const CompilationCache& increCachedInfo, const IncreKind incrementalKind, const bool targetIsWin)
    : builder(builder), increCachedInfo(increCachedInfo), incrementalKind(incrementalKind), targetIsWin(targetIsWin)
{
}

void WrapVirtualFunc::CheckAndWrap(CustomTypeDef& customTypeDef)
{
    auto selfTy = customTypeDef.GetType();
    for (auto& vtableIt : customTypeDef.GetDefVTable().GetTypeVTables()) {
        auto parentTy = vtableIt.GetSrcParentType();
        if (parentTy == selfTy) {
            continue;
        }
        auto parentDef = parentTy->GetClassDef();
        auto& parentVTable = parentDef->GetDefVTable().GetExpectedTypeVTable(*parentDef->GetType());
        CJC_ASSERT(!parentVTable.IsEmpty());
        CJC_ASSERT(parentVTable.GetMethodNum() == vtableIt.GetMethodNum());
        for (size_t i = 0; i < vtableIt.GetMethodNum(); ++i) {
            auto& curVirMethodInfo = vtableIt.GetVirtualMethods()[i];
            if (curVirMethodInfo.GetVirtualMethod()->IsPureAbstract()) {
                continue;
            }
            auto& parentVirMethodInfo = parentVTable.GetVirtualMethods()[i];
            auto wrapper = CreateVirtualWrapperIfNeeded(curVirMethodInfo, parentVirMethodInfo, *selfTy, customTypeDef, *parentTy);
            if (incrementalKind != IncreKind::INVALID) {
                HandleVirtualFuncWrapperForIncrCompilation(wrapper, *curVirMethodInfo.GetVirtualMethod());
            }
            if (!wrapper) {
                continue;
            }
            customTypeDef.UpdateVtableItem(*parentTy, i, wrapper, selfTy);
        }
    }
}

void WrapVirtualFunc::HandleVirtualFuncWrapperForIncrCompilation(const Function* wrapper, const Function& curFunc)
{
    CJC_ASSERT(!curFunc.GetSrcCodeIdentifier().empty());
    const auto& cachedVirDep = increCachedInfo.virtualFuncDep;
    const std::string& rawMangleName = curFunc.GetRawMangledName();
    // compiler add func doesn't have rawMangle
    if (curFunc.TestAttr(Attribute::COMPILER_ADD) && rawMangleName.empty()) {
        return;
    }
    if (rawMangleName.empty()) {
        CJC_ABORT();
        return;
    }
    if (wrapper) {
        curVirtFuncWrapDep.emplace(rawMangleName, wrapper->GetIdentifierWithoutPrefix());
    }
    if (incrementalKind != IncreKind::INCR || cachedVirDep.empty()) {
        return;
    }
    if (auto it = cachedVirDep.find(rawMangleName); it != cachedVirDep.end()) {
        if (wrapper) {
            if (it->second != wrapper->GetIdentifierWithoutPrefix()) {
                delVirtFuncWrapForIncr[rawMangleName] = it->second;
            }
        } else {
            delVirtFuncWrapForIncr[rawMangleName] = it->second;
        }
    }
}

WrapVirtualFunc::WrapperFuncGenericTable WrapVirtualFunc::GetReplaceTableForVirtualFunc(
    const ClassType& parentTy, const std::string& funcIdentifier, const VirtualMethodInfo& parentFuncInfo)
{
    auto genericParentTypeArgs = parentTy.GetCustomTypeDef()->GetGenericTypeParams();
    auto instParentTypeArgs = parentTy.GetTypeArgs();
    if (!genericParentTypeArgs.empty()) {
        CJC_ASSERT(genericParentTypeArgs.size() == instParentTypeArgs.size());
    }
    WrapperFuncGenericTable resultTable;
    size_t newGenericIdx = 0;
    for (size_t i = 0; i < genericParentTypeArgs.size(); ++i) {
        resultTable.replaceTable.emplace(genericParentTypeArgs[i], instParentTypeArgs[i]);
    }
    auto parentMethodGenericTys = parentFuncInfo.GetGenericTypeParams();
    for (auto& parentMethodGenericTy : parentMethodGenericTys) {
        auto srcIdentifier = "fT" + std::to_string(newGenericIdx++);
        auto tyIdentifier = funcIdentifier + '_' + srcIdentifier;
        auto funcGenericParam = builder.GetType<GenericType>(tyIdentifier, srcIdentifier);
        resultTable.funcGenericTypeParams.emplace_back(funcGenericParam);
        resultTable.replaceTable.emplace(parentMethodGenericTy, funcGenericParam);
    }
    CJC_ASSERT(resultTable.funcGenericTypeParams.size() == parentMethodGenericTys.size());
    for (size_t i = 0; i < resultTable.funcGenericTypeParams.size(); ++i) {
        std::vector<Type*> newUpperBounds;
        for (auto ty : parentMethodGenericTys[i]->GetUpperBounds()) {
            newUpperBounds.emplace_back(ReplaceRawGenericArgType(*ty, resultTable.replaceTable, builder));
        }
        resultTable.funcGenericTypeParams[i]->SetUpperBounds(newUpperBounds);
    }
    return resultTable;
}

void WrapVirtualFunc::CreateWrapperFuncBody(Function& wrapperFunc,
    const VirtualMethodInfo& childFuncInfo, Type& selfTy, WrapVirtualFunc::WrapperFuncGenericTable& genericTable)
{
    /*
        interface I<T> {
            func foo(a: T) {}
        }
            class <: I<Bool> {
                func foo(a: Bool) {}
                public func foo_wrapper(a: Box<Bool>&) {
                    foo(UnBox(a))
                }
            }
    */
    // if there is override method in child class, `rawFunc` is this method, otherwise is parent class method
    auto rawFunc = childFuncInfo.GetVirtualMethod();
    auto wrapperFuncType = wrapperFunc.GetFuncType();
    auto wrapperRetTy = wrapperFuncType->GetReturnType();
    auto body = builder.CreateBlockGroup(wrapperFunc);
    wrapperFunc.InitBody(*body);

    std::vector<Value*> args;
    for (auto ty : wrapperFuncType->GetParamTypes()) {
        args.emplace_back(builder.CreateParameter(ty, INVALID_LOCATION, wrapperFunc));
    }

    auto entry = builder.CreateBlock(body);
    body->SetEntryBlock(entry);
    auto ret =
        CreateAndAppendExpression<Allocate>(builder, builder.GetType<RefType>(wrapperRetTy), wrapperRetTy, entry);
    wrapperFunc.SetReturnValue(*ret->GetResult());

    Type* instParentType = childFuncInfo.GetInstParentType();
    if (instParentType->IsReferenceType() || (instParentType->IsStruct() && rawFunc->TestAttr(Attribute::MUT))) {
        instParentType = builder.GetType<RefType>(instParentType);
    }
    auto expectedParamTypes = wrapperFuncType->GetParamTypes();
    for (auto& ty : expectedParamTypes) {
        ty = RemoveBoxTypeShellIfNeed(*ty);
    }
    if (!rawFunc->TestAttr(Attribute::STATIC)) {
        if (auto modal = rawFunc->GetFuncType()->GetParamTypes()[0]->StripAllRefs()->GetModalInfo();
            modal != ModalInfo()) {
            instParentType = builder.WithModal(instParentType, modal);
        }
        expectedParamTypes[0] = instParentType;
    }

    Type* applyRetTy = rawFunc->GetFuncType()->GetReturnType();
    if (applyRetTy->IsGenericRelated()) {
        applyRetTy = RemoveBoxTypeShellIfNeed(*wrapperRetTy);
    }

    CJC_ASSERT(args.size() == expectedParamTypes.size());
    for (size_t i = 0; i < expectedParamTypes.size(); ++i) {
        auto [castedArg, castedArgExprs] =
            TypeCastOrBoxIfNeeded(*args[i], *expectedParamTypes[i], builder, *entry, INVALID_LOCATION);
        entry->AppendExpressions(castedArgExprs);
        args[i] = castedArg;
    }
    std::vector<Type*> instArgTypes;
    instArgTypes.reserve(genericTable.funcGenericTypeParams.size());
    for (auto& funcGenericParam : genericTable.funcGenericTypeParams) {
        instArgTypes.emplace_back(funcGenericParam);
    }
    auto thisInstTy = &selfTy;
    if (thisInstTy->IsReferenceType()) {
        thisInstTy = builder.GetType<RefType>(thisInstTy);
    }
    auto apply = CreateAndAppendExpression<Apply>(builder, applyRetTy, rawFunc, FuncCallContext{
        .args = args,
        .instTypeArgs = instArgTypes,
        .thisType = thisInstTy}, entry);
    apply->SetDebugLocation(rawFunc->GetDebugLocation());
    auto [res, resExprs] =
        TypeCastOrBoxIfNeeded(*apply->GetResult(), *wrapperRetTy, builder, *entry, INVALID_LOCATION);
    entry->AppendExpressions(resExprs);
    CreateAndAppendExpression<Store>(builder, builder.GetUnitTy(), res, wrapperFunc.GetReturnValue(), entry);
    entry->AppendExpression(builder.CreateTerminator<Exit>(entry));
}

FuncType* WrapVirtualFunc::GetWrapperFuncType(FuncType& parentFuncTyWithoutThisArg,
    Type& selfTy, const std::unordered_map<const GenericType*, Type*>& replaceTable, bool isStatic, ModalInfo& modal)
{
    auto erasedFuncTy =
        StaticCast<FuncType*>(ReplaceRawGenericArgType(parentFuncTyWithoutThisArg, replaceTable, builder));
    auto wrapperParamTypes = erasedFuncTy->GetParamTypes();
    auto wrapperRetTy = erasedFuncTy->GetReturnType();
    auto parentParamTypes = parentFuncTyWithoutThisArg.GetParamTypes();
    auto parentRetType = parentFuncTyWithoutThisArg.GetReturnType();
    CJC_ASSERT(wrapperParamTypes.size() == parentParamTypes.size());
    for (size_t i = 0; i < wrapperParamTypes.size(); ++i) {
        if (!VirMethodParamTypeIsMatched(*wrapperParamTypes[i], *parentParamTypes[i])) {
            wrapperParamTypes[i] = CreateBoxRefTypeIfNeed(*wrapperParamTypes[i], builder);
        }
    }
    if (!VirMethodReturnTypeIsMatched(*wrapperRetTy, *parentRetType)) {
        wrapperRetTy = CreateBoxRefTypeIfNeed(*wrapperRetTy, builder);
    }

    if (!isStatic) {
        Type* thisArgTy = builder.GetType<RefType>(&selfTy); // builder.GetType<RefType>(funcInfo.typeInfo.parentType);
        if (!selfTy.IsReferenceType()) {
            thisArgTy = builder.GetType<RefType>(builder.GetAnyTy());
        }
        thisArgTy = builder.WithModal(thisArgTy, modal);
        wrapperParamTypes.insert(wrapperParamTypes.begin(), thisArgTy);
    }
    return builder.GetType<FuncType>(wrapperParamTypes, wrapperRetTy);
}

FuncType* WrapVirtualFunc::RemoveThisArg(FuncType* funcTy)
{
    auto paramTys = funcTy->GetParamTypes();
    auto retTy = funcTy->GetReturnType();
    return builder.GetType<FuncType>(std::vector<Type*>(paramTys.begin() + 1, paramTys.end()), retTy);
}

// change this function to class method, to much args in functions called by this function
Function* WrapVirtualFunc::CreateVirtualWrapperIfNeeded(const VirtualMethodInfo& funcInfo,
    const VirtualMethodInfo& parentFuncInfo, Type& selfTy, CustomTypeDef& customTypeDef, const ClassType& parentTy)
{
    auto curFunc = funcInfo.GetVirtualMethod();
    // 1. Judge if need virtual wrapper
    if (!JudgeIfNeedVirtualWrapper(parentFuncInfo, *curFunc, selfTy, builder)) {
        return nullptr;
    }
    auto isStatic = curFunc->TestAttr(Attribute::STATIC);
    auto parentFuncTy = parentFuncInfo.GetOriginalFuncType();
    auto parentFuncTyWithoutThisArg = !isStatic ? RemoveThisArg(parentFuncTy) : parentFuncTy;
    auto funcIdentifier = CHIRMangling::GenerateVirtualFuncMangleName(curFunc, customTypeDef, &parentTy, true);
    // ensure every method is wrapped exactly once. This occurs in split operator, where three vtable entries use
    // the same function
    if (auto ca = wrapperCache.find(funcIdentifier); ca != wrapperCache.cend()) {
        return ca->second;
    }
    // 2. Collect replace map for generic type params
    auto genericTable = GetReplaceTableForVirtualFunc(parentTy, funcIdentifier, parentFuncInfo);
    // 3. Get func type
    auto modal = isStatic ? ModalInfo() : curFunc->GetFuncType()->GetParamTypes()[0]->StripAllRefs()->GetModalInfo();
    auto wrapperTy =
        GetWrapperFuncType(*parentFuncTyWithoutThisArg, selfTy, genericTable.replaceTable, isStatic, modal);
    // 4. Create the function
    auto funcSrcIdentifier = "";
    auto rawMangledName = "";
    auto packageName = customTypeDef.GetPackageName();
    bool isImported =
        customTypeDef.TestAttr(Attribute::IMPORTED) && parentTy.GetCustomTypeDef()->TestAttr(Attribute::IMPORTED);
    bool parentIsFromExtend = ParentDefIsFromExtend(customTypeDef, *parentTy.GetClassDef());
    auto wrapperFunc = builder.CreateFunction(wrapperTy,
        funcIdentifier, funcSrcIdentifier, rawMangledName, packageName, genericTable.funcGenericTypeParams);
    wrapperFunc->Set<WrappedRawMethod>(curFunc);
    wrapperFunc->AppendAttributeInfo(curFunc->GetAttributeInfo());
    // A forwarding wrapper executes in its caller's region.
    wrapperFunc->EnableAttr(Attribute::EXCLAVE);
    wrapperFunc->EnableAttr(Attribute::NO_REFLECT_INFO);
    wrapperFunc->EnableAttr(Attribute::NO_DEBUG_INFO);
    if (isImported && !parentIsFromExtend) {
        wrapperFunc->EnableAttr(Attribute::IMPORTED);
    } else {
        wrapperFunc->DisableAttr(Attribute::IMPORTED);
    }
    customTypeDef.AddMethod(wrapperFunc);
    // For cjmp, try delete virutal wrapper function when final func gererated.
    TryDeleteVirtuallWrapperFunc(customTypeDef, *wrapperFunc, builder);
    wrapperFunc->Set<LinkTypeInfo>(Linkage::EXTERNAL);
    if (parentIsFromExtend) {
        // weak_odr is invalid in windows, we have to set internal
        if (targetIsWin) {
            wrapperFunc->Set<LinkTypeInfo>(Linkage::INTERNAL);
        } else {
            wrapperFunc->Set<LinkTypeInfo>(Linkage::WEAK_ODR);
        }
    }

    wrapperCache[std::move(funcIdentifier)] = wrapperFunc;
    if (isImported && !parentIsFromExtend) {
        return wrapperFunc;
    }
    // 5. Create the function body if the raw function is not imported
    CreateWrapperFuncBody(*wrapperFunc, funcInfo, selfTy, genericTable);
    return wrapperFunc;
}

VirtualWrapperDepMap&& WrapVirtualFunc::GetCurVirtFuncWrapDep()
{
    return std::move(curVirtFuncWrapDep);
}

VirtualWrapperDepMap&& WrapVirtualFunc::GetDelVirtFuncWrapForIncr()
{
    return std::move(delVirtFuncWrapForIncr);
}
