// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements functions related to the Unix crash signal handler.
 */

#include "cangjie/Driver/TempFileManager.h"
#include "cangjie/Macro/InvokeUtil.h"

#if (defined RELEASE)
#include "SignalUtil.h"

#include <cstddef>

namespace {
// standby stack size after stack overflow
constexpr size_t SIGNAL_STACK_SIZE = 8192;
constexpr size_t SIGNAL_NUM = 6;
// We treat following signals as crashes.
constexpr int SIGNALS[SIGNAL_NUM] = {SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGSEGV, SIGTRAP};
const std::vector<std::string> SIGNALS_STR = {"SIGABRT", "SIGBUS", "SIGFPE", "SIGILL", "SIGSEGV", "SIGTRAP"};

// Upper bound for the threads that lost the race to wait for the reporting thread to exit the process.
constexpr unsigned int CRASH_REPORT_TIMEOUT_SECONDS = 5;
std::atomic<bool> g_isReportingCrash{false};

void SignalHandler(int signum)
{
    // Only the first crashing thread reports the ICE and deletes temporary files, it then terminates the process.
    // Other threads must neither write anything nor exit before that.
    if (g_isReportingCrash.exchange(true)) {
        for (unsigned int left = CRASH_REPORT_TIMEOUT_SECONDS; left > 0;) {
            left = sleep(left);
        }
        _exit(128 + signum); // Add 128 to return the same error code as if the program crashed.
    }
    Cangjie::Signal::ConcurrentSynchronousSignalHandler(signum);
}
} // namespace

namespace Cangjie {
void CreateAltSignalStack()
{
    // The alternate signal stack is a per-thread attribute, so its memory must not be shared between threads.
    alignas(std::max_align_t) static thread_local char altStack[SIGNAL_STACK_SIZE];

    // If there is an existing alternate signal stack, we do not introduce new one.
    stack_t current = {};
    if (sigaltstack(nullptr, &current) != 0 || (current.ss_flags & SS_ONSTACK) != 0 ||
        (current.ss_sp && current.ss_size >= SIGNAL_STACK_SIZE)) {
        return;
    }

    stack_t sigstack = {};
    sigstack.ss_sp = static_cast<void*>(altStack);
    sigstack.ss_size = SIGNAL_STACK_SIZE;
    if (sigaltstack(&sigstack, nullptr) != 0) {
        InternalError("Failed to create a backup stack for the thread.");
    }
}

void RegisterCrashSignalHandler()
{
    struct sigaction sa;
    sa.sa_handler = SignalHandler;
    sigemptyset(&sa.sa_mask);
    // Block the crash signals, so that a fault inside the handler terminates the process.
    // `SA_RESETHAND` is not an option, a second crashing thread would kill the process during the report.
    for (auto& sig : SIGNALS) {
        (void)sigaddset(&sa.sa_mask, sig);
    }
    sa.sa_flags = SA_ONSTACK;
    for (auto& sig : SIGNALS) {
        if (sigaction(sig, &sa, nullptr) == -1) {
            // Even if sigaction failed, we are still able to continue our compiling.
            continue;
        }
    }
}
} // namespace Cangjie

#else
#include <csignal>
#endif // (defined NDEBUG)

namespace {
void SigintHandler(int signum)
{
    Cangjie::TempFileManager::Instance().DeleteTempFilesSignalSafe();
    _exit(signum + 128);  // Add 128 to return the same error code as if the program crashed.
}
} // namespace

namespace Cangjie {
void RegisterCrtlCSignalHandler()
{
    struct sigaction sa;
    sa.sa_handler = SigintHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    (void)sigaction(SIGINT, &sa, nullptr);
}
} // namespace Cangjie
