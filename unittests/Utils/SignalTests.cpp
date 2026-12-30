// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "gtest/gtest.h"
#include "cangjie/Basic/StringConvertor.h"
#include "cangjie/Basic/Version.h"
#include "cangjie/Frontend/CompilerInstance.h"
#include "cangjie/Utils/FileUtil.h"
#include "cangjie/Utils/ICEUtil.h"
#include "cangjie/Utils/Signal.h"

#ifndef _WIN32
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

#include <condition_variable>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace Cangjie;

#ifdef PROJECT_SOURCE_DIR
// Gets the absolute path of the project from the compile parameter.
const std::string PRPJECT_PATH = PROJECT_SOURCE_DIR;
#else
// Just in case, give it a default value.
// Assume the initial is in the build directory.
const std::string PRPJECT_PATH = "..";
#endif

#ifndef _WIN32
const int STACK_OVERFLOW_RETURN_CODE = SIGSEGV + 128;
const std::unordered_map<std::string, int> signalStringValueMap = {{"SIGABRT", SIGABRT}, {"SIGFPE", SIGFPE},
    {"SIGSEGV", SIGSEGV}, {"SIGILL", SIGILL}, {"SIGTRAP", SIGTRAP}, {"SIGBUS", SIGBUS}};
#else
const DWORD STACK_OVERFLOW_RETURN_CODE = EXCEPTION_STACK_OVERFLOW;
const std::unordered_map<std::string, int> signalStringValueMap = {
    {"SIGABRT", SIGABRT}, {"SIGFPE", SIGFPE}, {"SIGSEGV", SIGSEGV}, {"SIGILL", SIGILL}};
#endif

const std::unordered_map<std::string, int64_t> moduleValueMap = {
    {"main", static_cast<int64_t>(CompileStage::COMPILE_STAGE_NUMBER)},
    {"parser", static_cast<int64_t>(CompileStage::PARSE)},
    {"sema", static_cast<int64_t>(CompileStage::SEMA)},
    {"chir", static_cast<int64_t>(CompileStage::CHIR)},
    {"codegen", static_cast<int64_t>(CompileStage::CODEGEN)},
    {"driver", static_cast<int64_t>(CompileStage::COMPILE_STAGE_NUMBER)}};

const std::string TEMP_CJ_FILE_NAME = PRPJECT_PATH + "/unittests/Utils/SignalTest.cj";
const std::string TEMP_ERROR_OUTPUT_NAME = "./tempError.txt";

class SignalTests : public testing::Test {
protected:
    void SetUp() override
    {
#ifdef _WIN32
        char* path = getcwd(NULL, 0);
        if (path == nullptr) {
            std::cerr << "Failed to get PWD!" << std::endl;
            _exit(1);
        }
        std::string tempPath = std::string(path);
        std::optional<std::wstring> tempValue = StringConvertor::StringToWString(tempPath);
        if (!tempValue.has_value()) {
            std::cerr << "Failed to set TMP environment variable!" << std::endl;
            _exit(1);
        }
        _wputenv_s(L"TMP", tempValue.value().c_str());
#else
        char* path = getenv("PWD");
        setenv("TMPDIR", path, 1);
#endif
        std::fstream tempFile;
        tempFile.open(TEMP_ERROR_OUTPUT_NAME, std::fstream::out);
        tempFile.close();
    }

    void TearDown() override
    {
        FileUtil::Remove(TEMP_ERROR_OUTPUT_NAME);
    }
};

std::string GetSignalString(std::string& signalValue, std::string& module)
{
    auto moduleStr = moduleValueMap.find(module);
    if (moduleStr == moduleValueMap.end()) {
        return "";
    }
    std::string result1 = Cangjie::ICE::MSG_PART_ONE + Cangjie::SIGNAL_MSG_PART_ONE;
    std::string result2 =
        Cangjie::SIGNAL_MSG_PART_TWO + Cangjie::ICE::MSG_PART_TWO + std::to_string(moduleStr->second) + "\n";
    if (signalValue == "StackOverflow") {
#ifndef _WIN32
        return CANGJIE_COMPILER_VERSION + "\n" + result1 + std::to_string(SIGSEGV) + result2;
#else
        return CANGJIE_COMPILER_VERSION + "\n" + result1 + std::to_string(STACK_OVERFLOW_RETURN_CODE) + result2;
#endif
    }
    auto found = signalStringValueMap.find(signalValue);
    if (found != signalStringValueMap.end()) {
        return CANGJIE_COMPILER_VERSION + "\n" + result1 + std::to_string(found->second) + result2;
    }
    return "";
}

void VerifyDeleteTempFile()
{
#ifdef _WIN32
    FILE* fp = popen("dir", "r");
#else
    FILE* fp = popen("ls", "r");
#endif
    std::string data;
    while (true) {
        int c = fgetc(fp);
        if (c <= 0) {
            break;
        }
        data.push_back(static_cast<char>(c));
    }
    pclose(fp);
    std::string tempFileName = "cangjie-tmp-";
    const char* index = strstr(data.c_str(), tempFileName.c_str());
    EXPECT_TRUE(index == nullptr);
}

void VerifyErrorOutput(std::string signalValue, std::string module)
{
    char c;
    std::string errorStr;
    std::fstream tempFile;
    tempFile.open(TEMP_ERROR_OUTPUT_NAME);
    while (tempFile.get(c)) {
        errorStr.push_back(c);
    }
    tempFile.close();
    std::string sigStr = GetSignalString(signalValue, module);
    EXPECT_EQ(errorStr, sigStr);
    VerifyDeleteTempFile();
}

#ifndef _WIN32

#define MAX_PATH 4096

int ExecuteProcess(
    std::string signalValue, std::string triggerPoint, std::vector<std::string> cjcArgs = {TEMP_CJ_FILE_NAME})
{
    std::stringstream ss;
    ss << signalValue << "_" << triggerPoint << "_" << TEMP_ERROR_OUTPUT_NAME;
    char buffer[MAX_PATH] = {0};
    if (readlink("/proc/self/exe", buffer, MAX_PATH) == -1) {
        return -1;
    }
    std::string exePath = FileUtil::GetDirPath(std::string(buffer)) + "/SignalTestCJC";
    cjcArgs.insert(cjcArgs.begin(), exePath);
    cjcArgs.emplace_back(ss.str());
    std::vector<char*> argv;
    for (auto& arg : cjcArgs) {
        argv.emplace_back(arg.data());
    }
    argv.emplace_back(nullptr);
    pid_t pid;
    pid_t wpid;
    int status;
    pid = fork();
    if (pid == 0) {
        if (execv(exePath.c_str(), argv.data()) == -1) {
            _exit(1);
        }
    } else if (pid > 0) {
        wpid = wait(&status);
        if (wpid == -1) {
            return -1;
        }
        if (WIFEXITED(status)) {
            return WEXITSTATUS(status); // return coce
        } else if (WIFSIGNALED(status)) {
            WTERMSIG(status); // signal code
        }
    } else {
        return -1;
    }
    return -1;
}

#else
DWORD ExecuteProcess(std::string signalValue, std::string triggerPoint)
{
    char buffer[MAX_PATH];
    GetModuleFileName(NULL, buffer, MAX_PATH);
    std::string exePath = FileUtil::GetDirPath(std::string(buffer)) + "\\SignalTestCJC.exe";

    std::stringstream ss;
    ss << exePath << " " << TEMP_CJ_FILE_NAME << " " << signalValue << "_" << triggerPoint << "_" << TEMP_ERROR_OUTPUT_NAME;
    std::string commandLine = ss.str();

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessA(exePath.c_str(), commandLine.data(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code;
    if (FALSE == GetExitCodeProcess(pi.hProcess, &exit_code)) {
        return 1;
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return exit_code;
}
#endif

#define CT(sig, module)                                                                                                \
    TEST_F(SignalTests, module##Signal##sig)                                                                           \
    {                                                                                                                  \
        EXPECT_EQ(ExecuteProcess(#sig, #module), sig + 128);                                                           \
        VerifyErrorOutput(#sig, #module);                                                                              \
    }

#define CTSO(module)                                                                                                   \
    TEST_F(SignalTests, module##StackOverflow)                                                                         \
    {                                                                                                                  \
        EXPECT_EQ(ExecuteProcess("StackOverflow", #module), STACK_OVERFLOW_RETURN_CODE);                                  \
        VerifyErrorOutput("StackOverflow", #module);                                                                   \
    }
CT(SIGABRT, main)
CT(SIGFPE, main)
CT(SIGSEGV, main)
CT(SIGILL, main)
#ifndef _WIN32
CT(SIGTRAP, main)
CT(SIGBUS, main)
#endif
CTSO(main)

CT(SIGABRT, parser)
CT(SIGFPE, parser)
CT(SIGSEGV, parser)
CT(SIGILL, parser)
#ifndef _WIN32
CT(SIGTRAP, parser)
CT(SIGBUS, parser)
#endif
CTSO(parser)

#ifdef __unix__
// The alternate signal stack is a per-thread attribute, threads alive at the same time must not share its memory.
TEST_F(SignalTests, AltSignalStackIsPerThread)
{
    constexpr size_t threadsNum = 8;
    std::mutex mtx;
    std::condition_variable cv;
    size_t installed = 0;
    std::set<void*> stacks;
    std::vector<std::thread> threads;
    for (size_t i = 0; i < threadsNum; ++i) {
        threads.emplace_back([&]() {
            Cangjie::CreateAltSignalStack();
            stack_t current = {};
            int ret = sigaltstack(nullptr, &current);
            std::unique_lock<std::mutex> lock(mtx);
            EXPECT_EQ(ret, 0);
            EXPECT_EQ(current.ss_flags & SS_DISABLE, 0);
            (void)stacks.insert(current.ss_sp);
            ++installed;
            cv.notify_all();
            // Keep the thread alive, otherwise its memory can be reused by another thread.
            cv.wait(lock, [&]() { return installed == threadsNum; });
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(stacks.size(), threadsNum);
}

// When several parser threads crash at the same time, exactly one complete ICE message is expected.
TEST_F(SignalTests, parserParallelStackOverflow)
{
    if (std::thread::hardware_concurrency() < 2) {
        GTEST_SKIP() << "At least 2 parser threads are required.";
    }
    constexpr int filesNum = 4; // ParallelStackOverflowCallback in SignalTestCJC.cpp depends on this number.
    constexpr int repeatTimes = 10;
    std::vector<std::string> args = {"--jobs", std::to_string(filesNum)};
    for (int i = 0; i < filesNum; ++i) {
        std::string fileName = "./parallelSignalTest" + std::to_string(i) + ".cj";
        std::ofstream(fileName) << "func f" << i << "() {}\n";
        args.emplace_back(fileName);
    }
    for (int i = 0; i < repeatTimes; ++i) {
        std::ofstream(TEMP_ERROR_OUTPUT_NAME, std::ofstream::trunc).close();
        EXPECT_EQ(ExecuteProcess("ParallelStackOverflow", "parser", args), STACK_OVERFLOW_RETURN_CODE);
        VerifyErrorOutput("StackOverflow", "parser");
    }
    for (int i = 0; i < filesNum; ++i) {
        FileUtil::Remove("./parallelSignalTest" + std::to_string(i) + ".cj");
    }
}
#endif

// CT(SIGABRT, sema)
// CT(SIGFPE, sema)
// CT(SIGSEGV, sema)
// CT(SIGILL, sema)
// #if __unix__
// CT(SIGTRAP, sema)
// CT(SIGBUS, sema)
// #endif
// CTSO(sema)

// CT(SIGABRT, chir)
// CT(SIGFPE, chir)
// CT(SIGSEGV, chir)
// CT(SIGILL, chir)
// #if __unix__
// CT(SIGTRAP, chir)
// CT(SIGBUS, chir)
// #endif
// CTSO(chir)

// CT(SIGABRT, codegen)
// CT(SIGFPE, codegen)
// CT(SIGSEGV, codegen)
// CT(SIGILL, codegen)
// #if __unix__
// CT(SIGTRAP, codegen)
// CT(SIGBUS, codegen)
// #endif
// CTSO(codegen)

// CT(SIGABRT, driver)
// CT(SIGFPE, driver)
// CT(SIGSEGV, driver)
// CT(SIGILL, driver)
// #if __unix__
// CT(SIGTRAP, driver)
// CT(SIGBUS, driver)
// #endif
// CTSO(driver)
