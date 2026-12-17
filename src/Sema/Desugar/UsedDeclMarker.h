// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file declares the class used to mark imported declarations used by a package.
 */

#ifndef CANGJIE_SEMA_USED_DECL_MARKER_H
#define CANGJIE_SEMA_USED_DECL_MARKER_H

#include <string_view>
#include <unordered_set>

#include "cangjie/AST/Node.h"
#include "cangjie/AST/Walker.h"

namespace Cangjie {
class GlobalOptions;
class ImportManager;
class TypeManager;

/**
 * Marks the imported declarations that are used by a source package and prunes the unused ones.
 *
 * The marker runs once, after generic instantiation: it keeps the layout members, the
 * virtual/interface/override members (kept unconditionally, because the vtable generated in this
 * package needs every slot implementation) and the members emitted implicitly by codegen/runtime,
 * and finally erases the imported declarations that are still unused. Generic instantiation itself
 * materializes only the members that are really referenced.
 */
class UsedDeclMarker {
public:
    UsedDeclMarker(const GlobalOptions& options, ImportManager& importManager, TypeManager& typeManager);

    /**
     * @brief mark imported declarations depended by the package as used, and erase unused ones.
     * @param pkg the source package to analyze the dependencies.
     */
    void MarkUsedPackageInFile(AST::Package& pkg);

private:
    // ---------------------------------------------------------------------------------------------
    // Dependency traversal
    // ---------------------------------------------------------------------------------------------

    /**
     * @brief analyze whether Node is being used or recursively analyze its dependencies.
     * @param node the node to be analyzed.
     * @param walkerId the current dependency analysis walker ID.
     */
    void MarkUsedNode(Ptr<AST::Node> node, unsigned walkerId);
    /**
     * @brief analyze whether decl is being used or recursively analyze its dependencies.
     * @param decl the declaration to be analyzed.
     * @param walkerId the current dependency analysis walker ID.
     * @return the visit action to continue the traversal.
     */
    AST::VisitAction MarkUsedDecl(Ptr<AST::Decl> decl, unsigned walkerId);
    /**
     * @brief mark only the signature dependencies of an imported function whose body is not compiled
     * in the current build (e.g. O0 calls it through its symbol).
     * @param func the function declaration to be analyzed.
     * @param walkerId the current dependency analysis walker ID.
     * @return true if the function body was skipped, false if normal marking should continue.
     */
    bool TryMarkSymbolOnlyFuncDependencies(AST::FuncDecl& func, unsigned walkerId);
    /** Record that an imported declaration is used and propagate the usage to its enclosing type. */
    void MarkImportedDeclUsed(AST::Decl& decl, unsigned walkerId);
    /** Mark the dependencies required by a nominal declaration: annotations, generics, inheritance. */
    void MarkNominalDependencies(AST::InheritableDecl& nominal, unsigned walkerId);
    /** Mark the layout and dispatch members that must be kept for a nominal declaration. */
    void MarkNominalRetentionMembers(AST::InheritableDecl& nominal, unsigned walkerId);
    /** Mark the imported extends of a used nominal declaration. */
    void MarkImportedExtends(AST::Decl& decl, unsigned walkerId);
    /** Mark declarations that are used implicitly by codegen/runtime. */
    void MarkImplicitlyUsedDecls(unsigned walkerId);
    /** Mark one entry of the implicit runtime declaration table. */
    void MarkImplicitDeclEntry(std::string_view typeName, std::string_view memberName, unsigned walkerId);
    /** Mark std.core members called by the sanitizer coverage pass inserted while building CHIR. */
    void MarkSancovUsedMembers(unsigned walkerId);
    /** Mark the members of @p decl named @p name as used. */
    void MarkMembersByName(AST::Decl& decl, std::string_view name, unsigned walkerId);

    // ---------------------------------------------------------------------------------------------
    // Package-level marking steps
    // ---------------------------------------------------------------------------------------------

    /** Mark the extends of built-in types, whose members are reached without source references. */
    void MarkBuiltinExtends(unsigned walkerId);
    /** Mark the declarations referenced by the source files. */
    void MarkSourceFiles(AST::Package& pkg, unsigned walkerId);
    /** Mark the dependencies introduced by declarations materialized during generic instantiation. */
    void MarkInstantiatedDecls(AST::Package& pkg, unsigned walkerId);
    /** Erase imported declarations that were not marked as used. */
    static void PruneUnusedImportedDecls(AST::Package& pkg);

    /** Types whose dependencies have already been collected in the current marking pass. */
    std::unordered_set<Ptr<AST::Ty>> visitedTys;
    const GlobalOptions& options;
    ImportManager& importManager;
    TypeManager& typeManager;
};
} // namespace Cangjie
#endif // CANGJIE_SEMA_USED_DECL_MARKER_H
