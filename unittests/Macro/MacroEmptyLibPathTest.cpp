// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include <string>
#include <vector>
#include "gtest/gtest.h"

#include "cangjie/AST/Node.h"
#include "cangjie/Macro/InvokeUtil.h"
#include "cangjie/Macro/MacroCall.h"
#include "cangjie/Utils/FileUtil.h"

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

using namespace Cangjie;

namespace {
struct OpenedLibHandle {
    InvokeRuntime::HANDLE handle{nullptr};
    const char* symbol{nullptr};

    OpenedLibHandle()
    {
#ifdef _WIN32
        handle = reinterpret_cast<InvokeRuntime::HANDLE>(LoadLibraryA("kernel32.dll"));
        symbol = "GetCurrentProcess";
#elif defined(__APPLE__)
        handle = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY);
        symbol = "malloc";
#else
        handle = dlopen("libc.so.6", RTLD_LAZY);
        symbol = "malloc";
#endif
    }

    ~OpenedLibHandle()
    {
        InvokeRuntime::ClearOpenedLibHandles();
#ifdef _WIN32
        if (handle != nullptr) {
            (void)FreeLibrary(reinterpret_cast<HMODULE>(handle));
        }
#elif defined(__linux__) || defined(__APPLE__)
        if (handle != nullptr) {
            (void)dlclose(handle);
        }
#endif
    }
};
} // namespace

// Regression for issue #1734: when libPath is empty, FindMacroDefMethod used to
// fall back to scanning every opened macro library handle by the bare method
// name. Because GetMacroFuncName is not injective, a colliding symbol exported
// by another loaded macro library would be silently executed. The fixed code
// must fail without resolving any symbol from the opened handles.
TEST(MacroEmptyLibPathTest, EmptyLibPathDoesNotScanOpenedLibHandles)
{
    OpenedLibHandle lib;
    ASSERT_NE(lib.handle, nullptr);
    ASSERT_NE(lib.symbol, nullptr);
    ASSERT_NE(InvokeRuntime::GetMethod(lib.handle, lib.symbol), nullptr);

    InvokeRuntime::ClearOpenedLibHandles();
    InvokeRuntime::SetOpenedLibHandles(lib.handle);

    AST::MacroExpandExpr expr;
    MacroCall macCall(&expr);
    macCall.methodName = lib.symbol;
    macCall.packageName = "victim";
    macCall.libPath.clear();

    EXPECT_FALSE(macCall.FindMacroDefMethod(nullptr));
    EXPECT_EQ(macCall.invokeFunc, nullptr);
}

// Regression for the globalOptions.macroLib path: resolving a macro call must pin the
// declaring package's own library instead of scanning other trusted libraries
// for a colliding symbol name. A colliding library alone must not be chosen.
TEST(MacroEmptyLibPathTest, TrustedMacroLibRejectsCollidingPackage)
{
    auto expected = FileUtil::JoinPath("trusted", "lib-macro_" + FileUtil::ToCjoFileName("pkg::victim") + LIB_SUFFIX);
    auto colliding = FileUtil::JoinPath("trusted", "lib-macro_collision" + LIB_SUFFIX);
    std::vector<std::string> files = {colliding, expected};
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", files, {}), expected);
}

TEST(MacroEmptyLibPathTest, TrustedMacroLibCollidingOnlyReturnsEmpty)
{
    std::vector<std::string> files = {FileUtil::JoinPath("trusted", "lib-macro_collision" + LIB_SUFFIX)};
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", files, {}), "");
}

TEST(MacroEmptyLibPathTest, TrustedMacroLibStdPackageUsesRuntimeLibName)
{
    auto stdBase = FileUtil::ConvertPackageNameToLibCangjieBaseFormat("std.core");
    ASSERT_FALSE(stdBase.empty());
    auto expected = FileUtil::JoinPath("runtime", "lib" + stdBase + LIB_SUFFIX);
    auto colliding = FileUtil::JoinPath("trusted", "lib-macro_" + FileUtil::ToCjoFileName("std.core") + LIB_SUFFIX);
    std::vector<std::string> files = {colliding, expected};
    EXPECT_EQ(FindTrustedMacroLibFile("std.core", files, {"std.core"}), expected);
    EXPECT_EQ(FindTrustedMacroLibFile("std.core", {colliding}, {"std.core"}), "");
}

TEST(MacroEmptyLibPathTest, LegacyCallRequiresUniquePreloadedPath)
{
    AST::MacroExpandExpr expr;
    MacroCall call(&expr);
    call.packageName = "pkg::victim";
    auto name = "lib-macro_" + FileUtil::ToCjoFileName(call.packageName) + LIB_SUFFIX;
    auto first = FileUtil::JoinPath("one", name);
    auto second = FileUtil::JoinPath("two", name);
    auto other = "lib-macro_other" + LIB_SUFFIX;
    CompleteLegacyMacroLibPath(call, {other});
    EXPECT_TRUE(call.libPath.empty());
    CompleteLegacyMacroLibPath(call, {first, second});
    EXPECT_TRUE(call.libPath.empty());
    CompleteLegacyMacroLibPath(call, {other, first, first});
    EXPECT_EQ(call.libPath, first);
    CompleteLegacyMacroLibPath(call, {second});
    EXPECT_EQ(call.libPath, first);
    call.libPath.clear();
    auto alias = first;
    auto sep = alias.find_last_of("/\\");
    alias.insert(sep, 1, alias[sep]);
    CompleteLegacyMacroLibPath(call, {first, alias, other});
    EXPECT_EQ(FileUtil::NormalizePath(call.libPath), FileUtil::NormalizePath(first));
    call.libPath.clear();
    CompleteLegacyMacroLibPath(call, {});
    EXPECT_TRUE(call.libPath.empty());
}

TEST(MacroEmptyLibPathTest, LegacyStdCallRequiresRuntimeLibrary)
{
    AST::MacroExpandExpr expr;
    MacroCall call(&expr);
    call.packageName = "std.deriving";
    auto runtime = "lib" + FileUtil::ConvertPackageNameToLibCangjieBaseFormat(call.packageName) + LIB_SUFFIX;
    auto other = "lib-macro_" + FileUtil::ToCjoFileName(call.packageName) + LIB_SUFFIX;
    CompleteLegacyMacroLibPath(call, {other});
    EXPECT_TRUE(call.libPath.empty());
    CompleteLegacyMacroLibPath(call, {other, runtime});
    EXPECT_EQ(call.libPath, runtime);
}

TEST(MacroEmptyLibPathTest, TrustedMacroLibRejectsCaseMismatchedLibraryName)
{
    auto expected = FileUtil::JoinPath("trusted", "lib-macro_" + FileUtil::ToCjoFileName("pkg::victim") + LIB_SUFFIX);
    auto wrongCase = expected;
    auto pos = wrongCase.find_last_of("/\\") + 1;
    wrongCase[pos] = 'L';
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", {wrongCase}, {}), "");
}

TEST(MacroEmptyLibPathTest, TrustedMacroLibRejectsAmbiguousTrustedPaths)
{
    auto name = "lib-macro_" + FileUtil::ToCjoFileName("pkg::victim") + LIB_SUFFIX;
    auto first = FileUtil::JoinPath("one", name);
    auto second = FileUtil::JoinPath("two", name);
    auto other = "lib-macro_other" + LIB_SUFFIX;
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", {first, second}, {}), "");
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", {other, first, second}, {}), "");
    // Repeated references to the same normalized path are only one candidate.
    auto duplicate = first;
    auto sepPos = duplicate.find_last_of("/\\");
    duplicate.insert(sepPos, 1, duplicate[sepPos]);
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", {first, first}, {}), first);
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", {first, duplicate}, {}), first);
    // A single matching path is still accepted alongside unrelated libraries.
    EXPECT_EQ(FindTrustedMacroLibFile("pkg::victim", {other, first}, {}), first);
}

TEST(MacroEmptyLibPathTest, OpenMacroLibReusesOpenedHandle)
{
    OpenedLibHandle lib;
    ASSERT_NE(lib.handle, nullptr);
    ASSERT_NE(lib.symbol, nullptr);
    auto symbolAddr = InvokeRuntime::GetMethod(lib.handle, lib.symbol);
    ASSERT_NE(symbolAddr, nullptr);
#ifdef _WIN32
    char pathBuf[MAX_PATH];
    DWORD len = GetModuleFileNameA(reinterpret_cast<HMODULE>(lib.handle), pathBuf, MAX_PATH);
    ASSERT_GT(len, 0);
    std::string libPath(pathBuf, len);
#elif defined(__APPLE__) || defined(__linux__)
    Dl_info info;
    ASSERT_NE(dladdr(symbolAddr, &info), 0);
    ASSERT_NE(info.dli_fname, nullptr);
    std::string libPath(info.dli_fname);
#endif
    InvokeRuntime::ClearOpenedLibHandles();
    auto first = InvokeRuntime::OpenMacroLibSymbolTable(libPath);
    ASSERT_NE(first, nullptr);
    auto opened = InvokeRuntime::GetOpenedLibHandles();
    ASSERT_EQ(opened.size(), 1);
    EXPECT_EQ(opened[0], first);
    EXPECT_EQ(InvokeRuntime::OpenMacroLibSymbolTable(libPath), first);
    EXPECT_EQ(InvokeRuntime::GetOpenedLibHandles().size(), 1);
    EXPECT_EQ(InvokeRuntime::CloseSymbolTable(first), 0);
    InvokeRuntime::ClearOpenedLibHandles();
}
