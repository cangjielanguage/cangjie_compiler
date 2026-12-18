// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements some utility functions.
 */

#ifdef __MINGW64__
#define _CRT_RAND_S // for secure random number generation on Windows.
#endif

#include "cangjie/Utils/Utils.h"

#include <cctype>
#include <cstdlib>
#if (defined(__linux__) && !defined(__ohos__) && !defined(__android__)) || defined(_WIN32)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif
#include <map>

#include "cangjie/Basic/Print.h"
#include "cangjie/Basic/SourceManager.h"
#include "cangjie/Utils/StdUtils.h"

#ifdef _WIN32
#include "WindowsPath.h"
#include <windows.h>
#else
#include "cangjie/Utils/FileUtil.h"
#include <fcntl.h>
#include <unistd.h>
#endif
namespace Cangjie::Utils {

namespace {
const std::map<std::string, OverflowStrategy> NAMES_TO_OVERFLOW_STRATEGY = {
    {"no", OverflowStrategy::NA},
    {"checked", OverflowStrategy::CHECKED},
    {"wrapping", OverflowStrategy::WRAPPING},
    {"throwing", OverflowStrategy::THROWING},
    {"saturating", OverflowStrategy::SATURATING},
};

const std::map<OverflowStrategy, std::string> OVERFLOW_STRATEGY_TO_NAMES = {
    {OverflowStrategy::NA, "no"},
    {OverflowStrategy::CHECKED, "checked"},
    {OverflowStrategy::WRAPPING, "wrapping"},
    {OverflowStrategy::THROWING, "throwing"},
    {OverflowStrategy::SATURATING, "saturating"},
};
} // namespace

OverflowStrategy StringToOverflowStrategy(const std::string& name)
{
    auto found = NAMES_TO_OVERFLOW_STRATEGY.find(name);
    if (found == NAMES_TO_OVERFLOW_STRATEGY.end()) {
        return OverflowStrategy::NA;
    }
    return found->second;
}

bool ValidOverflowStrategy(const std::string& name)
{
    return NAMES_TO_OVERFLOW_STRATEGY.count(name) != 0;
}

std::string OverflowStrategyName(const OverflowStrategy& overflowStrategy)
{
    auto found = OVERFLOW_STRATEGY_TO_NAMES.find(overflowStrategy);
    CJC_ASSERT(found != OVERFLOW_STRATEGY_TO_NAMES.end());
    return found->second;
}

std::string GenerateRandomHexString()
{
#ifdef _WIN32
    unsigned int randomInt = 0;
    rand_s(&randomInt);
    std::stringstream stream;
    stream << std::hex << static_cast<unsigned int>(randomInt);
    return stream.str();
#else
    int randomInt = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd > 0) {
        (void)read(fd, &randomInt, sizeof(int));
    }
    (void)close(fd);
    std::stringstream stream;
    stream << std::hex << static_cast<unsigned int>(randomInt);
    return stream.str();
#endif
}

std::optional<int> TryParseInt(const std::string& str)
{
    if (str.empty()) {
        return std::nullopt;
    }
    int res = 0;
    bool isValid = std::all_of(str.begin(), str.end(), [](auto c) { return std::isdigit(c); });
    if (isValid) {
        if (auto r = Stoi(str)) {
            res = *r;
        } else {
            isValid = false;
        }
    }
    if (!isValid) {
        return std::nullopt;
    }
    return {res};
}

/* Get Mangled name for wrapper function of macro. */
std::string GetMacroFuncName(const std::string& fullPackageName, bool isAttr, const std::string& ident)
{
    const std::string prefixForAttrMacro = "macroCall_a_";
    const std::string prefixForPlainMacro = "macroCall_c_";
    auto macroFuncName = (isAttr ? prefixForAttrMacro : prefixForPlainMacro) + ident + "_" + fullPackageName;
    /* '.' is not allowed in cangjie function name, so replace '.' to '_' */
    std::replace(macroFuncName.begin(), macroFuncName.end(), '.', '_');

    /* ':' is not allowed in cangjie function name, so replace ':' to '_' */
    std::replace(macroFuncName.begin(), macroFuncName.end(), ':', '_');
    return macroFuncName;
}

std::vector<std::string> StringifyArgumentVector(int argc, const char** argv)
{
    std::vector<std::string> args;
    // Convert all arguments to strings
    for (int i = 0; i < argc; ++i) {
        if (!argv[i]) {
            continue;
        }
        args.emplace_back(argv[i]);
    }
    return args;
}

std::unordered_map<std::string, std::string> StringifyEnvironmentPointer(const char** envp)
{
    std::unordered_map<std::string, std::string> environmentVars;
    if (!envp) {
        return environmentVars;
    }
    // Read all environment variables
    for (int i = 0;; i++) {
        if (!envp[i]) {
            break;
        }
        std::string item(envp[i]);
        if (auto pos = item.find('='); pos != std::string::npos) {
            auto key = item.substr(0, pos);
#ifdef _WIN32
            // Environment variable names in Windows is case-insensitive, so they need to be unified to all UPPERCASE.
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::toupper(c); });
#endif
            environmentVars.emplace(key, item.substr(pos + 1));
        };
    }
    return environmentVars;
}

#ifndef _WIN32
static std::vector<std::string> GetPathsFromEnvironmentVars(
    const std::unordered_map<std::string, std::string>& environmentVars)
{
    const std::string pathLit = "PATH";
    std::vector<std::string> searchPaths;
    if (environmentVars.find(pathLit) != environmentVars.end()) {
        searchPaths = Cangjie::FileUtil::SplitEnvironmentPaths(environmentVars.at(pathLit));
    }
    return searchPaths;
}
#endif

std::string GetRootPackageName(const std::string& fullPackageName)
{
    if (fullPackageName.empty()) {
        return "default";
    }
    if (std::count(fullPackageName.begin(), fullPackageName.end(), '`') % 2 != 0) { // 2 means '`' should be pairs.
        return "";
    }
    if (fullPackageName[0] == '`') {
        size_t secondPos = fullPackageName.find('`', 1);
        return fullPackageName.substr(0, secondPos + 1);
    }
    if (auto dotPos = fullPackageName.find("."); dotPos != std::string::npos) {
        return fullPackageName.substr(0, dotPos + 1);
    }
    return fullPackageName;
}

bool IsSameRootPackage(const std::string& lhs, const std::string& rhs)
{
    if (lhs.empty() || rhs.empty()) {
        return false; // GetRootPackageName maps an absent name to "default".
    }
    auto normalizedRoot = [](const std::string& name) {
        // --test-only adds the suffix to the full package name, not its root.
        const auto& suffix = SourceManager::testPkgSuffix;
        const bool isTest = name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
        if (isTest && name.size() == suffix.size()) {
            return std::string{};
        }
        auto root = GetRootPackageName(isTest ? name.substr(0, name.size() - suffix.size()) : name);
        if (!root.empty() && root.back() == '.') {
            root.pop_back();
        }
        // Do not trust a partial quoted identifier returned at a dot boundary.
        return std::count(root.begin(), root.end(), '`') % 2 == 0 ? root : std::string{};
    };
    auto root = normalizedRoot(lhs);
    return !root.empty() && root == normalizedRoot(rhs);
}

#ifdef _WIN32
std::optional<std::string> GetApplicationPath()
{
    char buffer[MAX_PATH];
    const DWORD ret = GetModuleFileNameA(nullptr, buffer, MAX_PATH);
    if (!IsCompleteWindowsPath(ret, sizeof(buffer))) {
        Cangjie::Errorf("Get path of cjc.exe failed.\n");
        return std::nullopt;
    }
    return std::string(buffer, ret);
}
#else
std::optional<std::string> GetApplicationPath(
    const std::string& argv0, const std::unordered_map<std::string, std::string>& environmentVars)
{
    auto maybeExePath = Cangjie::FileUtil::GetAbsPath(
        Cangjie::FileUtil::FindProgramByName(argv0, GetPathsFromEnvironmentVars(environmentVars)));
    if (!maybeExePath.has_value()) {
        Cangjie::Errorf("Get path of %s failed.\n", argv0.c_str());
        return std::nullopt;
    }
    std::string exePath = maybeExePath.value();
    const std::string environmentPathsSpecialCharacters = ":;";
    // environmentPathsSpecialCharacters (for example, `:` or `;`) has special meaning in LD_LIBRARY_PATH.
    // To be able to call tools (to be specific, opt and llc) that require setting of LD_LIBRARY_PATH, appearance
    // of these special characters in cjc installation path will cause problems.
    if (exePath.find_first_of(environmentPathsSpecialCharacters) != std::string::npos) {
        Cangjie::Errorf("Invalid cjc installation path: %s\n", exePath.c_str());
        Cangjie::Infof("Do not install `cjc` under a path that contains the following characters: %s\n",
            environmentPathsSpecialCharacters.c_str());
        return std::nullopt;
    }
    return {exePath};
}
#endif

void FreeIdleMemoryToOS()
{
    // there is no `malloc_trim` in <malloc.h> of Android.
#if defined(__linux__) && !defined(__ohos__) && !defined(__android__)
    malloc_trim(0);
#elif defined(_WIN32)
    _heapmin();
#elif defined(__APPLE__)
    malloc_zone_t *default_zone = malloc_default_zone();
    if (default_zone) {
        malloc_zone_pressure_relief(default_zone, 0);
    }
#endif
}

void ThrowNullPointerException()
{
#ifndef CANGJIE_ENABLE_GCOV
    throw NullPointerException();
#else
    CJC_ABORT();
#endif
}
} // namespace