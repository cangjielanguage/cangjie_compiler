// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file declares the Utility functions for Modules.
 */

#ifndef CANGJIE_MODULES_UTILS_H
#define CANGJIE_MODULES_UTILS_H

#include "cangjie/AST/Node.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Basic/Utils.h"
#include "cangjie/Modules/ImportManager.h"

namespace Cangjie::Modules {
template <typename T> bool IsAllFuncDecl(T& results)
{
    for (auto it : results) {
        if (it && it->astKind != AST::ASTKind::FUNC_DECL && it->astKind != AST::ASTKind::MACRO_DECL) {
            return false;
        }
    }
    return true;
}

enum class PackageRelation { NONE, CHILD, SAME_MODULE, SAME_PACKAGE };
/**
 * Get what relation 'srcFullPackageName' is to 'targetFullPackageName'.
 * Eg: 1. srcFullPackageName: a, targetFullPackageName: b, return NONE.
 *     2. srcFullPackageName: a.b, targetFullPackageName: a, return CHILD.
 *     3. srcFullPackageName: a.b, targetFullPackageName: a.c, return SAME_MODULE.
 *     4. srcFullPackageName: a.b, targetFullPackageName: a.b, return SAME_PACKAGE.
 * Note: If one package is a testcase, we'll remove its '$test' suffix first.
 */
PackageRelation GetPackageRelation(const std::string& srcFullPkgName, const std::string& targetFullPkgName);

/**
 * Return true if 'srcFullPackageName' is direct parent package of 'targetFullPackageName'.
 * Eg: 1. srcFullPackageName: a, targetFullPackageName: a.b, return true.
 *     2. srcFullPackageName: a, targetFullPackageName: a.b.c, return false.
 */
inline bool IsSuperPackage(const std::string& srcFullPackageName, const std::string& targetFullPackageName)
{
    auto pureSrcFullPackageName = ImportManager::IsTestPackage(srcFullPackageName) ?
        ImportManager::GetMainPartPkgNameForTestPkg(srcFullPackageName) : srcFullPackageName;
    auto pureTargetFullPackageName = ImportManager::IsTestPackage(targetFullPackageName) ?
        ImportManager::GetMainPartPkgNameForTestPkg(targetFullPackageName) : targetFullPackageName;
    if (pureTargetFullPackageName.rfind(pureSrcFullPackageName, 0) == 0) {
        // don't split org name, make it part of root package name.
        auto srcNames = Utils::SplitQualifiedName(pureSrcFullPackageName);
        auto targetNames = Utils::SplitQualifiedName(pureTargetFullPackageName);
        return srcNames.size() + 1 == targetNames.size();
    }
    return false;
}

inline std::string RelationToString(PackageRelation relation)
{
    return relation == PackageRelation::NONE       ? "irrelevant"
        : relation == PackageRelation::CHILD       ? "child"
        : relation == PackageRelation::SAME_MODULE ? "same module"
                                                   : "same package";
}

inline bool IsVisible(const AST::Node& node, PackageRelation relation)
{
    return node.TestAnyAttr(AST::Attribute::PUBLIC) || relation == PackageRelation::SAME_PACKAGE ||
        (node.TestAttr(AST::Attribute::PROTECTED) && relation != PackageRelation::NONE) ||
        (node.TestAttr(AST::Attribute::INTERNAL) &&
            (relation == PackageRelation::CHILD || relation == PackageRelation::SAME_PACKAGE));
}

// A re-export must be visible to the importer and at least as accessible as the new import.
inline AST::AccessLevel RequiredExportLevel(
    PackageRelation relation, AST::AccessLevel level = AST::AccessLevel::PRIVATE)
{
    using AST::AccessLevel;
    if (relation == PackageRelation::NONE) {
        return AccessLevel::PUBLIC;
    }
    return relation == PackageRelation::SAME_MODULE ? std::max(level, AccessLevel::PROTECTED) : level;
}

inline void AddImportedDeclToMap(
    const AST::OrderedDeclSet& decls, AST::OrderedDeclSet& targetSet, AST::AccessLevel importLevel)
{
    for (auto decl : decls) {
        if (IsCompatibleAccessLevel(importLevel, GetAccessLevel(*decl))) {
            targetSet.emplace(decl);
        }
    }
}

inline AST::OrderedDeclSet GetVisibleDeclToMap(
    const AST::OrderedDeclSet& decls, AST::AccessLevel importLevel, PackageRelation relation)
{
    AST::OrderedDeclSet ret;
    std::copy_if(decls.cbegin(), decls.cend(), std::inserter(ret, ret.end()), [importLevel, relation](auto decl) {
        return IsCompatibleAccessLevel(importLevel, GetAccessLevel(*decl)) && IsVisible(*decl, relation);
    });
    return ret;
}

const std::string NO_CJO_HELP_INFO =
    "check if the .cjo file of the package exists in CANGJIE_PATH or CANGJIE_HOME, or use "
    "'--import-path' to specify the .cjo file path";

/**
 * Whether the body of an imported declaration is compiled in the current compilation instead of being
 * called through its symbol: imported const declarations, frozen functions under CHIR optimization, and
 * static member variables pulled in together with their source-imported static initializer.
 *
 * Sema import marking and AST2CHIR must agree on this predicate: the marker may only skip the body
 * dependencies of a declaration when CHIR will not translate that body in this package.
 */
bool IsImportedDeclBodyCompiled(const AST::Decl& decl, const GlobalOptions& opts);
} // namespace Cangjie::Modules

#endif
