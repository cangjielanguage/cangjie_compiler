// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/GenerateVTable/VTableGenerator.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/IR/Type/ClassDef.h"
#include "cangjie/CHIR/IR/Type/ExtendDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include <utility>

using namespace Cangjie;
using namespace Cangjie::CHIR;

namespace {
// `key` is generic type param in def and def's extends
// `value` is instantiated type args in current CustomType
std::unordered_map<const GenericType*, Type*> GetInstMapFromDefAndExtends(const CustomType& type, CHIRBuilder& builder)
{
    std::unordered_map<const GenericType*, Type*> replaceTable;
    auto def = type.GetCustomTypeDef();
    // `def` may be generic decl, generic instantiated decl or just normal decl
    // only generic decl can generate replaceTable
    if (!def->TestAttr(Attribute::GENERIC)) {
        return replaceTable;
    }
    auto genericParams = def->GetGenericTypeParams();
    auto instantiatedArgs = type.GetTypeArgs();
    if (!genericParams.empty()) {
        CJC_ASSERT(genericParams.size() == instantiatedArgs.size());
    }
    for (size_t i = 0; i < genericParams.size(); ++i) {
        // e.g. interface I<T> {}; open class A<T> <: I<(T, T)> {}; class B <: A<Int32> {}
        // when `classType` is `A<Int32>`, item in `replaceTable` is {A::T, Int32}
        replaceTable.emplace(genericParams[i], instantiatedArgs[i]);
    }

    for (const auto& extend : type.GetApplicableExtends(builder)) {
        replaceTable.insert(extend.genericTypeMap.begin(), extend.genericTypeMap.end());
    }
    return replaceTable;
}

bool FuncMayBeInVtable(const Function& func)
{
    if (func.IsConstructor() || func.IsFinalizer()) {
        return false;
    }
    if (func.GetFuncKind() == FuncKind::ANNOFACTORY_FUNC) {
        return false;
    }
    if (func.Get<WrappedRawMethod>() != nullptr) {
        return false;
    }
    if (func.TestAttr(Attribute::GENERIC_INSTANTIATED)) {
        return false;
    }
    return func.TestAttr(Attribute::PUBLIC) || func.TestAttr(Attribute::PROTECTED) ||
        (func.TestAttr(Attribute::STATIC) && !func.TestAttr(Attribute::PRIVATE));
}

void UpdateInstanceAttr(VTableInDef& vtable)
{
    // copy attr to instance
    for (auto& vtableIt : vtable.GetModifiableTypeVTables()) {
        for (auto& infoIt : vtableIt.GetModifiableVirtualMethods()) {
            if (infoIt.GetVirtualMethod()->IsPureAbstract()) {
                continue;
            }
            if (!infoIt.GetVirtualMethod()->TestAttr(Attribute::VIRTUAL)) {
                infoIt.GetVirtualMethod()->EnableAttr(Attribute::FINAL);
            }
        }
    }
}

std::vector<CustomTypeDef*> CollectBrotherDefs(const ExtendDef& curExtend, CHIRBuilder& builder)
{
    auto extends = curExtend.GetExtendedType()->GetApplicableExtends(builder);
    std::vector<CustomTypeDef*> brotherDefs;
    for (const auto& extend : extends) {
        // A sibling extension may supply methods only when its constraints are
        // guaranteed by the current extension's type arguments and bounds.
        if (extend.extendDef != &curExtend) {
            brotherDefs.emplace_back(extend.extendDef);
        }
    }

    auto extendedTy = DynamicCast<CustomType*>(curExtend.GetExtendedType());
    if (extendedTy != nullptr) {
        brotherDefs.emplace_back(extendedTy->GetCustomTypeDef());
    }
    return brotherDefs;
}
}

VTableGenerator::VTableGenerator(CHIRBuilder& builder)
    : builder(builder)
{
}

std::vector<Function*> VTableGenerator::GetAllMethods(const Type& ty)
{
    std::vector<Function*> methods;
    // all methods belonging to some type, include methods in class/sturct/enum/interface/extend
    if (auto customTy = DynamicCast<const CustomType*>(&ty)) {
        auto other = customTy->GetCustomTypeDef()->GetMethods();
        methods.insert(methods.end(), other.begin(), other.end());
    }
    // Only methods available throughout this type's current generic context may update its table.
    for (const auto& extend : ty.GetApplicableExtends(builder)) {
        auto m = extend.extendDef->GetMethods();
        methods.insert(methods.end(), m.begin(), m.end());
    }

    return methods;
}

void VTableGenerator::CollectCurDefMethodsMayBeInVtable(const Type& type, std::vector<Function*>& publicFuncs)
{
    for (auto func : GetAllMethods(type)) {
        if (FuncMayBeInVtable(*func)) {
            publicFuncs.emplace_back(func);
        }
    }
}

VirtualMethodInfo VTableGenerator::CreateVirtualFuncInfo(
    Function& method, Type& originalParentType, const std::unordered_map<const GenericType*, Type*>& replaceTable)
{
    auto originalFuncType = method.GetFuncType();
    auto originalParamTypes = originalFuncType->GetParamTypes();
    std::vector<Type*> instParamTypes;
    for (auto type : originalParamTypes) {
        instParamTypes.emplace_back(ReplaceRawGenericArgType(*type, replaceTable, builder));
    }
    auto sigType = builder.GetType<FuncType>(instParamTypes, builder.GetUnitTy());
    auto instParentType = ReplaceRawGenericArgType(originalParentType, replaceTable, builder);
    auto instRetType = ReplaceRawGenericArgType(*originalFuncType->GetReturnType(), replaceTable, builder);
    auto condition = FuncSigInfo{method.GetSrcCodeIdentifier(), sigType, method.GetGenericTypeParams()};
    return VirtualMethodInfo(
        std::move(condition), &method, method.GetAttributeInfo(), *originalFuncType, *instParentType, *instRetType);
}

bool VTableGenerator::IsSigTypeMatched(const VirtualMethodInfo& curFuncInfo, const VirtualMethodInfo& funcInfoInVtable)
{
    // static method can not override non-static method
    if (curFuncInfo.GetAttributeInfo().TestAttr(Attribute::STATIC) !=
        funcInfoInVtable.GetAttributeInfo().TestAttr(Attribute::STATIC)) {
        return false;
    }

    // abstract method can not override implemented method
    if (curFuncInfo.GetVirtualMethod()->IsPureAbstract() && !funcInfoInVtable.GetVirtualMethod()->IsPureAbstract()) {
        return false;
    }

    return funcInfoInVtable.FuncSigIsMatched(
        curFuncInfo.GetCondition(), curFuncInfo.GetAttributeInfo().TestAttr(Attribute::STATIC), builder);
}

bool VTableGenerator::VirtualFuncShouldAddToVTableInItsOwnParent(ClassType& ownParent, ClassType& alreadyIn)
{
    auto [cached, firstQuery] = instantiatedParentTypes.try_emplace(&ownParent);
    auto& inheritanceList = cached->second;
    if (firstQuery) {
        auto res = ownParent.GetCustomTypeDef()->GetType()->CalculateGenericTyMapping(ownParent);
        CJC_ASSERT(res.first);
        for (auto ty : ownParent.GetCustomTypeDef()->GetImplementedInterfaceTys()) {
            auto instTy = StaticCast<ClassType*>(ReplaceRawGenericArgType(*ty, res.second, builder));
            GetAllInstantiatedParentType(*instTy, builder, inheritanceList);
        }
        if (auto superClass = ownParent.GetSuperClassTy(&builder)) {
            GetAllInstantiatedParentType(*superClass, builder, inheritanceList);
        }
    }
    return std::find(inheritanceList.begin(), inheritanceList.end(), &alreadyIn) == inheritanceList.end();
}

bool VTableGenerator::UpdateVtable(VirtualMethodInfo& curFuncInfo, VTableInDef& vtable)
{
    // update rules:
    // 1. method in sub type udpate method in parent type
    // 2. method in interface update method in brother interface
    // 3. method in class update method in brother interface
    // 4. method in interface can NOT update method in brother class
    bool maybeAddNewItemToVtable = true;
    for (auto& vtableIt : vtable.GetModifiableTypeVTables()) {
        for (auto& funcInfo : vtableIt.GetModifiableVirtualMethods()) {
            if (IsSigTypeMatched(curFuncInfo, funcInfo)) {
                auto parent = DynamicCast<ClassType*>(curFuncInfo.GetInstParentType());
                auto existingParent = DynamicCast<ClassType*>(funcInfo.GetInstParentType());
                // An ancestor interface's default must not replace a more specific implementation.
                if (parent != nullptr && existingParent != nullptr && parent != existingParent &&
                    parent->GetClassDef()->IsInterface() && existingParent->IsEqualOrSubTypeOf(*parent, builder)) {
                    maybeAddNewItemToVtable = false;
                    break;
                }
                funcInfo.UpdateMethodInfo(curFuncInfo);
                // if a function declared in sub type updates its parent type's vtable, then don't need to
                // add new item to vtable
                // but if a function updates its brother type's vtable(rules 2 and 3), then maybe this function
                // will be added in vtable under its parent type
                /* e.g.
                    interface I1 { func foo() {} }
                    open class C1 { open public func foo() {} }
                    class C2 <: C1 & I1 {}

                    in class C2's vtable, interface I1 is brother type of class C1, method `C1::foo` overrides
                    method `I::foo`, but `C1::foo` still need to be added under class C1
                    C2's vtable {
                        I1: { foo: ()->Unit, C1::foo } --> `C1::foo` updated I1's vtable
                        C1: { foo: ()->Unit, C1::foo } --> but still need to add it in C1's vtable
                    }
                */
                auto parentTy = DynamicCast<ClassType*>(curFuncInfo.GetInstParentType());
                if (parentTy == nullptr) {
                    // if current function is declared in struct or enum, it must be sub type
                    maybeAddNewItemToVtable = false;
                } else {
                    // maybe update many times
                    // update one function from class's parent interface or class's brother interface,
                    // but it can't be guaranteed which function is visited first, so `&=` is needed
                    maybeAddNewItemToVtable &=
                        VirtualFuncShouldAddToVTableInItsOwnParent(*parentTy, *vtableIt.GetSrcParentType());
                }
                break;
            }
        }
        // must visit all src parent types, maybe one function update many virtual function in different src parent type
    }
    return maybeAddNewItemToVtable;
}

void VTableGenerator::MergeVtable(ClassType& instParentTy, VTableInDef& vtable)
{
    auto replaceTable = GetInstMapFromDefAndExtends(instParentTy, builder);
    auto funcsMayBeInVtable = GetAllMethods(instParentTy);

    // update vtable, visit all possible methods in vtable, including
    //   a. static and non-static methods
    //   b. methods in parent def and parent's extend def
    for (auto func : funcsMayBeInVtable) {
        if (!FuncMayBeInVtable(*func)) {
            continue;
        }
        auto parentType = func->GetParentCustomTypeOrExtendedType();
        CJC_NULLPTR_CHECK(parentType);
        auto funcInfo = CreateVirtualFuncInfo(*func, *parentType, replaceTable);
        auto maybeAddNewItemToVtable = UpdateVtable(funcInfo, vtable);
        if (maybeAddNewItemToVtable && IsVirtualFunction(*funcInfo.GetVirtualMethod())) {
            vtable.AddNewItemToTypeVTable(instParentTy, std::move(funcInfo));
        }
    }
}

void VTableGenerator::UpdateAbstractMethodWithImplementedMethod(
    VTableInDef& vtable, const ClassType& curParentTy, VirtualMethodInfo& abstractFuncInfo)
{
    bool done = false;
    for (auto& vtableIt : vtable.GetModifiableTypeVTables()) {
        // must be from brother interface
        // Note: method declared in class also can override method in interface,
        // but this case has been handled in front step
        if (vtableIt.GetSrcParentType()->GetClassDef()->IsClass() || vtableIt.GetSrcParentType() == &curParentTy) {
            continue;
        }
        for (auto& funcInfo : vtableIt.GetModifiableVirtualMethods()) {
            // skip abstract method, need use implemented method to override abstract method
            if (funcInfo.GetVirtualMethod()->IsPureAbstract()) {
                continue;
            }
            if (IsSigTypeMatched(funcInfo, abstractFuncInfo)) {
                abstractFuncInfo = funcInfo;
                done = true;
                break;
            }
        }
        if (done) {
            break;
        }
    }
}

void VTableGenerator::UpdateAbstractMethodInVtable(VTableInDef& vtable)
{
    for (auto& vtableIt : vtable.GetModifiableTypeVTables()) {
        for (auto& funcInfo : vtableIt.GetModifiableVirtualMethods()) {
            // skip non-abstract method, only update abstract method
            if (!funcInfo.GetVirtualMethod()->IsPureAbstract()) {
                continue;
            }
            UpdateAbstractMethodWithImplementedMethod(vtable, *vtableIt.GetSrcParentType(), funcInfo);
        }
    }
}

// `key` is generic type param in def, def's parents and def's parents' extend
// `value` is instantiated type args in current Type
std::unordered_map<const GenericType*, Type*> VTableGenerator::GetInstMapFromDefIncludeParents(
    const CustomTypeDef& def, const Type& curType)
{
    auto instMap = def.GetType()->CalculateGenericTyMapping(curType).second;
    std::vector<ClassType*> inheritanceList;
    // Expand ancestry again in the instantiated context: newly applicable extensions
    // may introduce additional generic interfaces whose parameters need a mapping.
    for (auto parent : def.GetSuperTypesRecusively(builder)) {
        auto instantiatedParent = StaticCast<ClassType*>(ReplaceRawGenericArgType(*parent, instMap, builder));
        GetAllInstantiatedParentType(*instantiatedParent, builder, inheritanceList);
    }
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (auto parent : inheritanceList) {
        replaceTable.merge(GetInstMapFromDefAndExtends(*parent, builder));
    }
    replaceTable.merge(instMap);

    return replaceTable;
}

void VTableGenerator::CollectMethodsFromAncestorInterfaceMayBeInVTable(
    ClassType& interface, std::vector<Function*>& methods, std::unordered_set<ClassType*>& visited)
{
    if (!visited.insert(&interface).second) {
        return;
    }
    CollectCurDefMethodsMayBeInVtable(interface, methods);
    for (auto parent : interface.GetImplementedInterfaceTys(&builder)) {
        CollectMethodsFromAncestorInterfaceMayBeInVTable(*parent, methods, visited);
    }
}

std::vector<Function*> VTableGenerator::CollectMethodsIncludeParentsMayBeInVtable(const CustomTypeDef& curDef,
    Type& curType, const std::unordered_map<const GenericType*, Type*>& replaceTable)
{
    std::vector<Function*> methods;
    std::unordered_set<ClassType*> visited;
    // Current and sibling extensions are handled separately; start with this definition's parents.
    for (auto parent : curDef.GetImplementedInterfaceTys()) {
        auto instantiatedParent = StaticCast<ClassType*>(ReplaceRawGenericArgType(*parent, replaceTable, builder));
        CollectMethodsFromAncestorInterfaceMayBeInVTable(*instantiatedParent, methods, visited);
    }
    if (auto classType = DynamicCast<ClassType*>(&curType); classType != nullptr && curDef.IsClass()) {
        auto super = classType->GetSuperClassTy(&builder);
        while (super != nullptr) {
            CollectCurDefMethodsMayBeInVtable(*super, methods);
            // A parent's empty extension may inherit its implementation from an interface default.
            for (auto parent : super->GetImplementedInterfaceTys(&builder)) {
                CollectMethodsFromAncestorInterfaceMayBeInVTable(*parent, methods, visited);
            }
            super = super->GetSuperClassTy(&builder);
        }
    }
    for (auto func : curDef.GetMethods()) {
        if (FuncMayBeInVtable(*func)) {
            methods.emplace_back(func);
        }
    }

    return methods;
}

std::vector<VirtualMethodInfo> VTableGenerator::CollectAllPublicAndProtectedMethods(const CustomTypeDef& curDef)
{
    std::vector<VirtualMethodInfo> allMethods;
    if (auto extendDef = DynamicCast<const ExtendDef*>(&curDef)) {
        auto brotherDefs = CollectBrotherDefs(*extendDef, builder);
        // get methods from brother extend's parent def and brother extend's def
        for (auto brotherDef : brotherDefs) {
            auto replaceTable =
                GetInstMapFromDefIncludeParents(*brotherDef, *extendDef->GetExtendedType());
            auto publicFuncs =
                CollectMethodsIncludeParentsMayBeInVtable(*brotherDef, *extendDef->GetExtendedType(), replaceTable);
            for (auto func : publicFuncs) {
                auto parentType = func->GetParentCustomTypeOrExtendedType();
                CJC_NULLPTR_CHECK(parentType);
                auto funcInfo = CreateVirtualFuncInfo(*func, *parentType, replaceTable);
                allMethods.emplace_back(std::move(funcInfo));
            }
        }
    }

    // get methods from current def
    std::unordered_map<const GenericType*, Type*> emptyTable;
    for (auto func : curDef.GetMethods()) {
        if (FuncMayBeInVtable(*func)) {
            auto parentType = func->GetParentCustomTypeOrExtendedType();
            CJC_NULLPTR_CHECK(parentType);
            auto funcInfo = CreateVirtualFuncInfo(*func, *parentType, emptyTable);
            allMethods.emplace_back(std::move(funcInfo));
        }
    }

    return allMethods;
}

void VTableGenerator::GenerateVTable(CustomTypeDef& customTypeDef)
{
    if (customTypeDef.TestAttr(Attribute::GENERIC_INSTANTIATED)) {
        return;
    }
    auto inheritanceList = customTypeDef.GetSuperTypesRecusively(builder);

    VTableInDef vtable;
    // 1. merge all parent vtable, from grand-parent to parent
    for (auto parent : inheritanceList) {
        MergeVtable(*parent, vtable);
    }

    // 2. use implemented method which declared in parent to override abstract method which declared in another parent
    /* e.g.
        interface A { func foo() {} }
        interface B { func foo(): Unit }
        class C <: A & B {}

        after step 1, class C's vtable is as follows:
        vtable {
            interface-A: [ foo: ()->Unit, A::foo ]
            interface-B: [ foo: ()->Unit, nullptr ]
        }
        we need to override abstract `foo` with `A::foo`, then it will be as follows:
        vtable {
            interface-A: [ foo: ()->Unit, A::foo ]
            interface-B: [ foo: ()->Unit, A::foo ]
        }
    */
    UpdateAbstractMethodInVtable(vtable);

    // 3. visit all public and protected methods related with current def, including
    //   a. static and non-static methods
    //   b. abstract and non-abstract methods
    //   c. methods in current def, current extended def and current extended parent def
    // not include methods declared in current parent def, they have been handled in step 1
    auto publicAndProtectedMethods = CollectAllPublicAndProtectedMethods(customTypeDef);
    for (auto& funcInfo : publicAndProtectedMethods) {
        auto maybeAddNewItemToVtable = UpdateVtable(funcInfo, vtable);
        if (!maybeAddNewItemToVtable) {
            continue;
        }
        if (customTypeDef.IsClassLike() && IsVirtualFunction(*funcInfo.GetVirtualMethod())) {
            auto srcParentType =
                StaticCast<ClassType*>(funcInfo.GetVirtualMethod()->GetParentCustomTypeOrExtendedType());
            vtable.AddNewItemToTypeVTable(*srcParentType, std::move(funcInfo));
        }
    }
    UpdateInstanceAttr(vtable);
    customTypeDef.SetVTable(std::move(vtable));
}
