// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements utilities for modules.
 */

#include "cangjie/Modules/ModulesUtils.h"

namespace Cangjie::Modules {
PackageRelation GetPackageRelation(const std::string& srcFullPkgName, const std::string& targetFullPkgName)
{
    auto pureSrcFullPackageName = ImportManager::IsTestPackage(srcFullPkgName)
        ? ImportManager::GetMainPartPkgNameForTestPkg(srcFullPkgName)
        : srcFullPkgName;
    auto pureTargetFullPackageName = ImportManager::IsTestPackage(targetFullPkgName)
        ? ImportManager::GetMainPartPkgNameForTestPkg(targetFullPkgName)
        : targetFullPkgName;
    if (pureSrcFullPackageName == pureTargetFullPackageName) {
        return PackageRelation::SAME_PACKAGE;
    }
    if (pureSrcFullPackageName == "" || pureTargetFullPackageName == "") {
        return PackageRelation::NONE;
    }

    auto srcPath = Utils::SplitQualifiedName(pureSrcFullPackageName);
    auto targetPath = Utils::SplitQualifiedName(pureTargetFullPackageName);
    if (targetPath.size() < srcPath.size() &&
        std::equal(targetPath.begin(), targetPath.end(), srcPath.begin(),
            srcPath.begin() + static_cast<ptrdiff_t>(targetPath.size()))) {
        return PackageRelation::CHILD;
    }

    return srcPath.front() == targetPath.front() ? PackageRelation::SAME_MODULE : PackageRelation::NONE;
}

namespace {
bool IsFrozenFuncCompiledHere(const AST::FuncDecl& funcDecl, const GlobalOptions& opts)
{
    return opts.IsCHIROptimizationLevelOverO2() && funcDecl.isFrozen && !funcDecl.TestAttr(AST::Attribute::ABSTRACT);
}
} // namespace

bool IsImportedDeclBodyCompiled(const AST::Decl& decl, const GlobalOptions& opts)
{
    if (!decl.TestAttr(AST::Attribute::IMPORTED)) {
        return false;
    }
    // 1. imported const func or var
    if (decl.IsConst()) {
        return true;
    }
    // 2. imported frozen func
    if (decl.astKind == AST::ASTKind::FUNC_DECL) {
        if (IsFrozenFuncCompiledHere(StaticCast<const AST::FuncDecl&>(decl), opts)) {
            return true;
        }
    }
    // 3. static member var, need to check static init func
    if (decl.TestAttr(AST::Attribute::STATIC) && decl.astKind == AST::ASTKind::VAR_DECL && decl.outerDecl != nullptr &&
        decl.outerDecl->IsNominalDecl()) {
        for (auto& member : decl.outerDecl->GetMemberDecls()) {
            if (member->TestAttr(AST::Attribute::CONSTRUCTOR) && member->TestAttr(AST::Attribute::STATIC) &&
                IsImportedDeclBodyCompiled(*member, opts)) {
                return true;
            }
        }
    }
    return false;
}
} // namespace Cangjie::Modules
