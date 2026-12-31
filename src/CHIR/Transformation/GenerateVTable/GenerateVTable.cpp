// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/GenerateVTable/GenerateVTable.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Transformation/GenerateVTable/UpdateOperatorVTable.h"
#include "cangjie/CHIR/Transformation/GenerateVTable/VTableGenerator.h"
#include "cangjie/CHIR/Transformation/GenerateVTable/WrapMutFunc.h"
#include "cangjie/CHIR/Transformation/GenerateVTable/WrapVirtualFunc.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"
#include "cangjie/Utils/ProfileRecorder.h"
#include "cangjie/Utils/TaskQueue.h"

using namespace Cangjie;
using namespace Cangjie::CHIR;

namespace {
bool CalleeIsMutFuncFromParent(Type* thisType, Function* callee, const Function& topLevelFunc)
{
    // thisType must be Struct
    if (thisType == nullptr || !thisType->StripAllRefs()->IsStruct()) {
        return false;
    }
    // callee must be mut func
    if (callee == nullptr || !callee->TestAttr(Attribute::MUT)) {
        return false;
    }
    // callee's parent must be from interface
    if (!callee->GetParentCustomTypeOrExtendedType()->IsClass()) {
        return false;
    }
    // current Apply is not in wrapper func
    return topLevelFunc.Get<WrappedRawMethod>() == nullptr;
}
} // namespace

GenerateVTable::GenerateVTable(Package& pkg, const std::vector<CustomTypeDef*>& defs,
    CHIRBuilder& b, const Cangjie::GlobalOptions& opts, const std::string& passName)
    : package(pkg), candidateDefs(defs), builder(b), opts(opts), passName(passName)
{
}

void GenerateVTable::CreateVTable()
{
    Utils::ProfileRecorder recorder(passName, "CreateVTable");
    size_t threadNum = opts.GetJobs();
    if (threadNum == 1) {
        auto vtableGenerator = VTableGenerator(builder);
        for (auto customDef : candidateDefs) {
            vtableGenerator.GenerateVTable(*customDef);
        }
    } else {
        Utils::TaskQueue taskQueue(threadNum);
        std::vector<std::unique_ptr<VTableGenerator>> vtableGeneratorList;
        
        for (auto customDef : candidateDefs) {
            auto vtableGenerator = std::make_unique<VTableGenerator>(builder);
            VTableGenerator* generatorPtr = vtableGenerator.get();
            vtableGeneratorList.emplace_back(std::move(vtableGenerator));
            
            taskQueue.AddTask<void>([generatorPtr, customDef]() {
                generatorPtr->GenerateVTable(*customDef);
            });
        }

        taskQueue.RunAndWaitForAllTasksCompleted();
    }
}

void GenerateVTable::UpdateOperatorVirFunc()
{
    Utils::ProfileRecorder recorder(passName, "UpdateOperatorVirFunc");
    UpdateOperatorVTable(package, builder).Update();
}

void GenerateVTable::CreateVirtualFuncWrapper(const IncreKind& kind, const CompilationCache& increCachedInfo,
    VirtualWrapperDepMap& curVirtFuncWrapDep, VirtualWrapperDepMap& delVirtFuncWrapForIncr)
{
    Utils::ProfileRecorder recorder(passName, "CreateVirtualFuncWrapper");
    bool targetIsWin = opts.target.os == Triple::OSType::WINDOWS;
    IncreKind tempKind = opts.enIncrementalCompilation ? kind : IncreKind::INVALID;
    auto wrapper = WrapVirtualFunc(builder, increCachedInfo, tempKind, targetIsWin);
    for (auto customDef : candidateDefs) {
        if (customDef->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        wrapper.CheckAndWrap(*customDef);
    }
    curVirtFuncWrapDep = wrapper.GetCurVirtFuncWrapDep();
    delVirtFuncWrapForIncr = wrapper.GetDelVirtFuncWrapForIncr();
}

void GenerateVTable::SetSrcFuncType() const
{
    Utils::ProfileRecorder recorder(passName, "SetSrcFuncType");
    auto getSrcFuncType = [](const ClassDef& parentDef, size_t index) -> FuncType* {
        const auto& vtable = parentDef.GetDefVTable().GetExpectedTypeVTable(*parentDef.GetType());
        CJC_ASSERT(!vtable.IsEmpty());
        CJC_ASSERT(index < vtable.GetMethodNum());
        auto srcFuncType = vtable.GetVirtualMethods()[index].GetOriginalFuncType();
        CJC_NULLPTR_CHECK(srcFuncType);
        return srcFuncType;
    };
    for (auto customTypeDef : candidateDefs) {
        const auto& vtable = customTypeDef->GetDefVTable().GetTypeVTables();
        for (const auto& it : vtable) {
            for (size_t i = 0; i < it.GetMethodNum(); ++i) {
                auto& funcInfo = it.GetVirtualMethods()[i];
                auto instance = funcInfo.GetVirtualMethod();
                if (!instance->IsPureAbstract()) {
                    instance->Set<OverrideSrcFuncType>(getSrcFuncType(*it.GetSrcParentType()->GetClassDef(), i));
                }
            }
        }
    }
}

void GenerateVTable::CreateMutFuncWrapper()
{
    Utils::ProfileRecorder recorder(passName, "CreateMutFuncWrapper");
    auto wrapper = WrapMutFunc(builder);
    for (auto customDef : candidateDefs) {
        if (customDef->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        wrapper.Run(*customDef);
    }
    mutFuncWrappers = wrapper.GetWrappers();
}

Function* GenerateVTable::GetMutFuncWrapper(const ApplyBase& apply, const Function& callee)
{
    auto parentDef = callee.GetParentCustomTypeDef();
    // Overrides retain the slot of the interface that originally declared the method.
    // Search every section, then instantiate that section in the callee's parent context.
    ClassType* sourceParent = nullptr;
    size_t offset = 0;
    for (const auto& table : parentDef->GetDefVTable().GetTypeVTables()) {
        const auto& methods = table.GetVirtualMethods();
        auto method = std::find_if(methods.begin(), methods.end(), [&callee](const VirtualMethodInfo& info) {
            return info.GetVirtualMethod() == &callee;
        });
        if (method != methods.end()) {
            sourceParent = table.GetSrcParentType();
            offset = static_cast<size_t>(std::distance(methods.begin(), method));
            break;
        }
    }
    CJC_NULLPTR_CHECK(sourceParent);
    auto calleeParent = apply.GetInstParentCustomTyOfCallee(builder);
    auto [matchedParent, parentMapping] = parentDef->GetType()->CalculateGenericTyMapping(*calleeParent);
    CJC_ASSERT(matchedParent);
    auto instParentType = ReplaceRawGenericArgType(*sourceParent, parentMapping, builder);
    auto receiverType = StaticCast<StructType*>(apply.GetThisType()->StripAllRefs());
    auto findWrapper = [&](const CustomTypeDef& def, const auto& replaceTable) -> Function* {
        for (const auto& table : def.GetDefVTable().GetTypeVTables()) {
            auto srcParentType = table.GetSrcParentType();
            if (ReplaceRawGenericArgType(*srcParentType, replaceTable, builder) != instParentType) {
                continue;
            }
            // The cache is in the definition's generic context, e.g. I<T> for S<T>.
            auto it = mutFuncWrappers.find(std::make_tuple(&def, srcParentType, offset));
            CJC_ASSERT(it != mutFuncWrappers.end());
            return it->second;
        }
        return nullptr;
    };
    auto receiverDef = receiverType->GetCustomTypeDef();
    auto [matched, receiverMapping] = receiverDef->GetType()->CalculateGenericTyMapping(*receiverType);
    CJC_ASSERT(matched);
    if (auto wrapper = findWrapper(*receiverDef, receiverMapping)) {
        return wrapper;
    }
    for (const auto& extend : receiverType->GetApplicableExtends(builder)) {
        if (auto wrapper = findWrapper(*extend.extendDef, extend.genericTypeMap)) {
            return wrapper;
        }
    }
    CJC_ABORT();
    return nullptr;
}

void GenerateVTable::UpdateFuncCall()
{
    Utils::ProfileRecorder recorder(passName, "UpdateFuncCall");
    auto preVisit1 = [](Expression& e) {
        auto dyExpr = DynamicCast<DynamicDispatch*>(&e);
        if (dyExpr == nullptr) {
            return VisitResult::CONTINUE;
        }
        auto callee = dyExpr->GetCallee();
        auto expectedCallee = GetCalleeInSrcParentType(
            *callee, dyExpr->GetMethodName(), dyExpr->Get<VirMethodOffset>());
        dyExpr->ReplaceOperand(callee, expectedCallee);
        return VisitResult::CONTINUE;
    };
    for (auto func : package.GetGlobalFuncsWithBody()) {
        if (func->TestAttr(Attribute::DESERIALIZED)) {
            Visitor::Visit(*func, preVisit1);
        }
    }

    auto preVisit2 = [this](Expression& e) {
        if (auto dyExpr = DynamicCast<DynamicDispatch*>(&e)) {
            e.Set<VirMethodOffset>(dyExpr->GetVirtualMethodOffset());
        } else if (auto apply = DynamicCast<ApplyBase*>(&e)) {
            auto callee = DynamicCast<Function*>(apply->GetCallee());
            if (CalleeIsMutFuncFromParent(apply->GetThisType(), callee, *e.GetTopLevelFunc())) {
                auto wrapperFunc = GetMutFuncWrapper(*apply, *callee);
                apply->ReplaceOperand(callee, wrapperFunc);
            }
        }
        return VisitResult::CONTINUE;
    };
    for (auto func : package.GetGlobalFuncsWithBody()) {
        Visitor::Visit(*func, preVisit2);
    }
}
