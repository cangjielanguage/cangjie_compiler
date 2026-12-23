// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements macro evaluation related apis for macro.
 */

#include "cangjie/Macro/MacroEvaluation.h"
#include "cangjie/Macro/TokenSerialization.h"

using namespace Cangjie;
using namespace AST;
using namespace InvokeRuntime;

namespace {
using TaskFunc = void* (*)(void*);
using InvokeNewTaskFromC = void* (*)(TaskFunc, void*);
using ReleaseHandleFromC = void (*)(void*);
/*
 * For compiled macro, evaluate macrocall by invoking method in runtime.
 */
struct ResetNotify {
    void* cFunc;
    void* param;
    ResetNotify(void* notifyFunc, void* notifyParam) : cFunc(notifyFunc), param(notifyParam)
    {
    }
};

struct MacroInvoke {
public:
    MacroCall* macCall;
    std::mutex mtx;
    std::condition_variable cv;
    bool isDataReady{false};
    explicit MacroInvoke(MacroCall* mc) : macCall(mc)
    {
    }
};

void ResetVariableFinishNotify(void* mi)
{
    auto mInvoke = static_cast<MacroInvoke*>(mi);
    // here, we need to wait main thread get the mutex first, and then cv.wait unlock the mutex,
    // then we get the lock and notify, to make sure that wait in main thread is before notify.
    std::unique_lock<std::mutex> lck(mInvoke->mtx);
    mInvoke->isDataReady = true;
    mInvoke->cv.notify_one();
}

HANDLE InvokeMacroFunc(HANDLE mc)
{
    auto pMacCall = static_cast<MacroCall*>(mc);
    auto pInvocation = pMacCall->GetInvocation();
    auto attrTksBytes = TokenSerialization::GetTokensBytes(pInvocation->attrs);
    auto inputTksBytes = TokenSerialization::GetTokensBytes(pInvocation->args);

    uint8_t* retBuffer{nullptr};
    if (pInvocation->hasAttr) {
        auto attrMacroFunc = reinterpret_cast<AttrFuncPtrT>(pMacCall->invokeFunc);
        retBuffer = attrMacroFunc(attrTksBytes.data(), static_cast<int64_t>(attrTksBytes.size()),
            inputTksBytes.data(), static_cast<int64_t>(inputTksBytes.size()), pMacCall);
    } else {
        auto commonMacroFunc = reinterpret_cast<CommonFuncPtrT>(pMacCall->invokeFunc);
        retBuffer = commonMacroFunc(inputTksBytes.data(), static_cast<int64_t>(inputTksBytes.size()), pMacCall);
    }
    pInvocation->newTokens = TokenSerialization::GetTokensFromBytes(retBuffer);
    if (retBuffer != nullptr) {
        free(retBuffer);
        retBuffer = nullptr;
    }
    pMacCall->isDataReady = true;
    return nullptr;
}

HANDLE InvokeMacro(HANDLE mi)
{
    // For serial macro expansion.
    auto mInvoke = static_cast<MacroInvoke*>(mi);
    // here, we need to wait main thread get the mutex first, and then cv.wait unlock the mutex,
    // then we get the lock and notify, to make sure that wait in main thread is before notify.
    std::unique_lock<std::mutex> lck(mInvoke->mtx);
    (void)InvokeMacroFunc(mInvoke->macCall);
    mInvoke->cv.notify_one();
    return nullptr;
}
bool InitMacroPkgGlobalVariable(const std::string& mpkgname, const std::string& libPath,
    InvokeNewTaskFromC invokeMethodFuncFromC, ReleaseHandleFromC invokeReleaseHandleFromC)
{
    // method: <PackageName>_global_init$_reset / <ModuleName>_<PackageName>_global_init$_reset
    auto method = MANGLE_CANGJIE_PREFIX + MANGLE_GLOBAL_PACKAGE_INIT_PREFIX + MangleUtils::GetOptPkgName(mpkgname) +
        SPECIAL_NAME_FOR_INIT_RESET_FUNCTION + MANGLE_FUNC_PARAM_TYPE_PREFIX + MANGLE_VOID_TY_SUFFIX;
    HANDLE handle = nullptr;
    if (!libPath.empty()) {
        handle = InvokeRuntime::OpenMacroLibSymbolTable(libPath);
    }
    InitGlobalFuncPtr initGlobalFunc = nullptr;
    if (handle != nullptr) {
        initGlobalFunc = reinterpret_cast<InitGlobalFuncPtr>(GetMethod(handle, method.c_str()));
    }
    if (!initGlobalFunc) {
        Warningln("could not find global reset method in macro dylib: ", method);
        return false;
    }
    MacroInvoke mi(nullptr);
    // Get the mutex before invoke thread.
    std::unique_lock<std::mutex> lck(mi.mtx);
    auto resetNotify = std::make_unique<ResetNotify>(reinterpret_cast<void*>(ResetVariableFinishNotify), &mi);
    auto coroutineHandle = invokeMethodFuncFromC(initGlobalFunc, resetNotify.get());
    CJC_NULLPTR_CHECK(coroutineHandle);
    // Unlock the mutex after invoke thread notify.
    mi.cv.wait(lck, [&mi] { return mi.isDataReady; });
    invokeReleaseHandleFromC(coroutineHandle);
    return true;
}
} // namespace

void MacroEvaluation::CollectMacroLibs()
{
    if (!ci->invocation.globalOptions.macroLib.empty()) {
        // Support to use --macro-lib option.
        // The following code will be deleted.
        auto dynFiles = GetMacroDefDynamicFiles();
        for (auto& dyfile : dynFiles) {
            auto handle = InvokeRuntime::OpenMacroLibSymbolTable(dyfile);
            if (handle == nullptr) {
                (void)ci->diag.Diagnose(DiagKind::can_not_open_macro_library, dyfile);
                return;
            }
        }
    }
}

void MacroEvaluation::EvaluateWithRuntime(MacroCall& macCall)
{
    if (useChildProcess) {
        // For lsp, send task to child process for expanding macrocall.
        if (SendMacroCallTask(macCall)) {
            if (!enableParallelMacro) {
                // If send task successful and in serial macro mode, wait for eval result from child process.
                WaitMacroCallEvalResult(macCall);
            }
        }
        return;
    }
    auto invokeMethodFuncFromC = reinterpret_cast<InvokeNewTaskFromC>(RuntimeInit::GetInstance().runtimeMethodFunc);
    if (enableParallelMacro) {
        // For parallel macro expansion.
        macCall.coroutineHandle = invokeMethodFuncFromC(InvokeMacroFunc, &macCall);
        CJC_NULLPTR_CHECK(macCall.coroutineHandle);
    } else {
        // For serial macro expansion.
        MacroInvoke mi(&macCall);
        // here we only have one main-thead, so we wouldn't have multi-thread change the attrTksBytes.
        // make sure that we get the mutex before invoke thread.
        std::unique_lock<std::mutex> lck(mi.mtx);
        macCall.coroutineHandle = invokeMethodFuncFromC(InvokeMacro, &mi);
        CJC_NULLPTR_CHECK(macCall.coroutineHandle);
        mi.cv.wait(lck, [&macCall] { return macCall.isDataReady; });
        ReleaseThreadHandle(macCall);
    }
}

void MacroEvaluation::InitGlobalVariable()
{
    // Find RunCJTask and ReleaseHandle from runtime dylib.
    auto invokeMethodFuncFromC = reinterpret_cast<InvokeNewTaskFromC>(RuntimeInit::GetInstance().runtimeMethodFunc);
    auto invokeReleaseHandleFromC =
        reinterpret_cast<ReleaseHandleFromC>(RuntimeInit::GetInstance().runtimeReleaseFunc);
    for (auto& [mpkgname, hasInit] : usedMacroPkgs) {
        if (hasInit) {
            continue;
        }
        bool initialized = InitMacroPkgGlobalVariable(
            mpkgname, GetUsedMacroPkgLibPath(mpkgname), invokeMethodFuncFromC, invokeReleaseHandleFromC);
        if (initialized) {
            usedMacroPkgs.at(mpkgname) = true;
        }
    }
}

void MacroEvaluation::ReleaseThreadHandle(MacroCall& macCall)
{
    auto invokeReleaseHandle =
        reinterpret_cast<ReleaseHandleFromC>(RuntimeInit::GetInstance().runtimeReleaseFunc);
    invokeReleaseHandle(macCall.coroutineHandle);
}