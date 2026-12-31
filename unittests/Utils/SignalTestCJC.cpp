// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#define main cjc
#include "../../src/main.cpp"
#undef main

#include <fcntl.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
#define SIGCBF(sig)                                                                                                    \
    void sig##Callback()                                                                                               \
    {                                                                                                                  \
        if (raise(sig) == 0) {                                                                                         \
            while (1) {                                                                                                \
            }                                                                                                          \
        }                                                                                                              \
    }

SIGCBF(SIGABRT)
SIGCBF(SIGFPE)
SIGCBF(SIGSEGV)
SIGCBF(SIGILL)

#ifndef _WIN32
SIGCBF(SIGTRAP)
SIGCBF(SIGBUS)
#endif
SIGCBF(SIGINT)

void RecursiveFunction(int* arr, int size)
{
    if (size == 0) {
        return;
    }
    int r = rand() % size;
    int* a = (int*)alloca(size * sizeof(int));
    for (int i = 0; i < size; i++) {
        a[i] = arr[r] * arr[i];
    }
    RecursiveFunction(a, size - 1);
}

void StackOverflowCallback()
{
    int num = rand();
    int arraySize = 102400;
    int* a = (int*)alloca(arraySize * sizeof(int));
    for (int i = 0; i < arraySize; i++) {
        a[i] = num * i + a[i];
    }
    RecursiveFunction(a, arraySize);
}

#ifndef _WIN32
// Overflow the stack with small frames like the parser does. The frames of RecursiveFunction are larger than the guard
// page, with several threads they would run over the guard page and corrupt the stack of another thread.
__attribute__((noinline)) int SmallFrameRecursiveFunction(int depth)
{
    volatile char frame[256] = {0};
    frame[0] = static_cast<char>(depth);
    if (depth < 0) {
        return 0;
    }
    return SmallFrameRecursiveFunction(depth + 1) + frame[0];
}

// Wait until all parser threads get here, so that they overflow their stacks at the same time.
void ParallelStackOverflowCallback()
{
    // SignalTests.cpp compiles 4 files with 4 jobs, `--jobs` is limited to the hardware concurrency.
    const unsigned int threadsNum = std::min(4U, std::thread::hardware_concurrency());
    constexpr auto timeout = std::chrono::seconds(10);
    static std::atomic<unsigned int> arrived{0};
    arrived++;
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (arrived < threadsNum) {
        if (std::chrono::steady_clock::now() >= deadline) {
            _exit(1); // The threads did not run in parallel, so the test must fail.
        }
        std::this_thread::yield();
    }
    (void)SmallFrameRecursiveFunction(0);
}

const std::unordered_map<std::string, Cangjie::SignalTest::SignalTestCallbackFuncType> signalStringCallbackFuncMap = {
    {"SIGABRT", SIGABRTCallback}, {"SIGFPE", SIGFPECallback}, {"SIGSEGV", SIGSEGVCallback}, {"SIGILL", SIGILLCallback},
    {"SIGTRAP", SIGTRAPCallback}, {"SIGBUS", SIGBUSCallback}, {"StackOverflow", StackOverflowCallback},
    {"ParallelStackOverflow", ParallelStackOverflowCallback}, {"SIGINT", SIGINTCallback}};
#else
const std::unordered_map<std::string, Cangjie::SignalTest::SignalTestCallbackFuncType> signalStringCallbackFuncMap = {
    {"SIGABRT", SIGABRTCallback}, {"SIGFPE", SIGFPECallback}, {"SIGSEGV", SIGSEGVCallback}, {"SIGILL", SIGILLCallback},
    {"StackOverflow", StackOverflowCallback}, {"SIGINT", SIGINTCallback}};
#endif

const std::unordered_map<std::string, Cangjie::SignalTest::TriggerPointer> stringTriggerPointerMap = {
    {"main", Cangjie::SignalTest::TriggerPointer::MAIN_POINTER},
    {"driver", Cangjie::SignalTest::TriggerPointer::DRIVER_POINTER},
    {"parser", Cangjie::SignalTest::TriggerPointer::PARSER_POINTER},
    {"sema", Cangjie::SignalTest::TriggerPointer::SEMA_POINTER},
    {"chir", Cangjie::SignalTest::TriggerPointer::CHIR_POINTER},
    {"codegen", Cangjie::SignalTest::TriggerPointer::CODEGEN_POINTER}};

// Linux:   SIGABRT, SIGFPE, SIGSEGV, SIGILL, SIGTRAP, SIGBUS
// Windows: SIGABRT, SIGFPE, SIGSEGV, SIGILL
void SetCallBackFunc(std::string arg)
{
    Cangjie::SignalTest::SignalTestCallbackFuncType fp = nullptr;
    Cangjie::SignalTest::TriggerPointer tp = Cangjie::SignalTest::TriggerPointer::NON_POINTER;
    auto pos = arg.find('_');
    if (pos == std::string::npos) {
        return;
    }
    std::string fpStr = arg.substr(0, pos);
    std::string tempStr = arg.substr(pos + 1, arg.size() - pos - 1);

    pos = tempStr.find('_');
    if (pos == std::string::npos) {
        return;
    }
    std::string tpStr = tempStr.substr(0, pos);
    int errorFd = STDERR_FILENO;
    if (fpStr != "SIGINT") {
        std::string fdStr = tempStr.substr(pos + 1, tempStr.size() - pos - 1);
        errorFd = open(fdStr.c_str(), O_WRONLY);
    }

    auto callbackFuncFound = signalStringCallbackFuncMap.find(fpStr);
    if (callbackFuncFound != signalStringCallbackFuncMap.end()) {
        fp = callbackFuncFound->second;
    } else {
        return;
    }

    auto triggerPointerFound = stringTriggerPointerMap.find(tpStr);
    if (triggerPointerFound != stringTriggerPointerMap.end()) {
        tp = triggerPointerFound->second;
    } else {
        fp = nullptr;
        return;
    }
    Cangjie::SignalTest::SetSignalTestCallbackFunc(fp, tp, errorFd);
}
} // namespace

int main(int argc, const char** argv, const char** envp)
{
    SetCallBackFunc(std::string(argv[argc - 1]));
    std::vector<char*> tempArgv;
    for (int i = 0; i < argc - 1; i++) {
        tempArgv.emplace_back(const_cast<char*>(argv[i]));
    }
    tempArgv.emplace_back(nullptr);
    return cjc(tempArgv.size() - 1, const_cast<const char**>(tempArgv.data()), envp);
}
