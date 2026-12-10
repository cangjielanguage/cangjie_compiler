// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements setting linkages for functions.
 */

#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"

#include "cangjie/AST/ASTContext.h"
#include "cangjie/AST/AttributePack.h"
#include "cangjie/AST/Clone.h"
#include "cangjie/AST/CommonPartSerialization.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Driver/StdlibMap.h"
#include "cangjie/Frontend/CompilerInstance.h"

using namespace Cangjie;
using namespace AST;

namespace {
bool IsSpecialFunction(const FuncDecl& fd)
{
    if (fd.TestAttr(Attribute::IMPORTED) || IsExternalForeign(fd)) {
        return true;
    }
    auto isGetCommandLineArgsFunc = fd.fullPackageName == CORE_PACKAGE_NAME && fd.identifier == GET_COMMAND_LINE_ARGS;
    auto isImplictUsed = Utils::In<std::string>(fd.fullPackageName, {CORE_PACKAGE_NAME, AST_PACKAGE_NAME}) &&
        fd.TestAttr(Attribute::IMPLICIT_USED);
    auto isToAny = fd.identifier == TO_ANY;
    auto isMainInvoke = fd.identifier == MAIN_INVOKE;
    return isGetCommandLineArgsFunc || isImplictUsed || isToAny || isMainInvoke;
}

void MarkFunctionLinkage(FuncDecl& fd, const Linkage linkage)
{
    fd.linkage = linkage;
    // Set linkage for the funcDecl obtained by desugaring parameters with default values
    if (fd.funcBody && !fd.funcBody->paramLists.empty()) {
        auto& funcParams = fd.funcBody->paramLists[0]->params;
        for (auto& param : funcParams) {
            if (param->desugarDecl) {
                param->desugarDecl->linkage = linkage;
            }
        }
    }
    if (fd.propDecl) {
        fd.propDecl->linkage = linkage;
    }
}

void MarkFunctionAsInternalLinkage(FuncDecl& fd)
{
    MarkFunctionLinkage(fd, Linkage::INTERNAL);
}

void MarkFunctionAsExternalLinkage(FuncDecl& fd)
{
    if (auto id = DynamicCast<InheritableDecl>(fd.outerDecl); id && id->linkage != Linkage::EXTERNAL) {
        id->linkage = Linkage::EXTERNAL;
    }
    if (fd.outerDecl) {
        if (fd.outerDecl->IsFunc()) {
            return; // Nested fuction should always be internal.
        }
    } else {
        if (!fd.TestAttr(Attribute::GLOBAL)) {
            return; // Non-toplevel/non-member function should always be internal.
        }
    }
    MarkFunctionLinkage(fd, Linkage::EXTERNAL);
}

inline void MarkVarDeclAbstractLinkage(VarDeclAbstract& vda)
{
    if (vda.IsExportedDecl() || vda.TestAttr(Attribute::IMPLICIT_USED)) {
        vda.linkage = Cangjie::Linkage::EXTERNAL;
    } else {
        vda.linkage = Cangjie::Linkage::INTERNAL;
    }
}

inline void MarkTypeAliasDeclLinkage(TypeAliasDecl& tad)
{
    if (tad.IsExportedDecl() || tad.TestAttr(Attribute::IMPLICIT_USED)) {
        tad.linkage = Cangjie::Linkage::EXTERNAL;
    } else {
        tad.linkage = Cangjie::Linkage::INTERNAL;
    }
}

/**
 * Some functions and classes in the core package are used by the compiler directly.
 * We filter them by their files.
 */
bool IsIntrinsicFile(const File& file)
{
    if (file.curPackage->fullPackageName != CORE_PACKAGE_NAME) {
        return false;
    }
    static const std::set<std::string> intrinsicFileNames{
        "future.cj",
        "runtime_call_throw_exception.cj",
    };
    return intrinsicFileNames.count(file.fileName) > 0;
}

inline bool IsInternalSrcExportedFunction(const FuncDecl& fd)
{
    return !fd.IsExportedDecl() && CanBeSrcExported(fd);
}

/**
 * Whether the .cjo writer exports @p decl even though the modifier analysis kept
 * it internal. For the common part of a CJMP package the writer exports every
 * global non-nominal declaration, because each one is a node of the
 * initialization dependency graph rebuilt from the common part. Mirrors
 * CanSkip4CJMP in ASTWriter.cpp.
 */
inline bool IsForceExportedInCommonPart(const Decl& decl, bool serializingCommon)
{
    return serializingCommon && !decl.IsNominalDecl() && !decl.IsBuiltIn() && decl.TestAttr(Attribute::GLOBAL);
}

/**
 * Whether the .cjo writer serializes the definition of @p decl in the common
 * part of a CJMP package. Mirrors IsGenericInCommonSerialization in
 * ASTWriter.cpp: every member of a generic declaration is serialized, except
 * the synthetic `static.init` function, which the specific part never loads.
 */
inline bool IsGenericInCommonSerialization(const Decl& decl, bool serializingCommon)
{
    if (!serializingCommon || !decl.outerDecl || !decl.outerDecl->TestAttr(Attribute::GENERIC)) {
        return false;
    }
    if (auto fd = DynamicCast<const FuncDecl*>(&decl); fd) {
        return !(fd->TestAttr(Attribute::STATIC, Attribute::CONSTRUCTOR) && fd->identifier == STATIC_INIT_FUNC);
    }
    return true;
}

/**
 * Auxiliary functions to iterate all functions in a nominal declaration.
 */
void IterateAllFunctionInStruct(InheritableDecl& inheritableDecl, const std::function<void(FuncDecl&)> action)
{
    for (auto& decl : inheritableDecl.GetMemberDecls()) {
        if (decl->astKind == ASTKind::FUNC_DECL) {
            auto funcDecl = StaticAs<ASTKind::FUNC_DECL>(decl.get());
            action(*funcDecl);
        }
        if (decl->astKind == ASTKind::PROP_DECL) {
            auto propDecl = StaticAs<ASTKind::PROP_DECL>(decl.get());
            for (OwnedPtr<FuncDecl>& funcDecl : propDecl->getters) {
                action(*funcDecl.get());
            }
            for (OwnedPtr<FuncDecl>& funcDecl : propDecl->setters) {
                action(*funcDecl.get());
            }
        }
    }
}

/**
 * Auxiliary functions to iterate all variables and properties in a nominal declaration.
 */
void IterateAllVariableInStruct(InheritableDecl& inheritableDecl, const std::function<void(VarDecl&)> action)
{
    for (auto& decl : inheritableDecl.GetMemberDecls()) {
        if (auto vd = DynamicCast<VarDecl>(decl.get())) {
            action(*vd);
        }
    }
}

/**
 * Auxiliary functions to iterate all functions in an package.
 */
void IterateAllMembersInStruct(InheritableDecl& inheritableDecl, const std::function<void(Decl&)> action)
{
    for (auto& decl : inheritableDecl.GetMemberDecls()) {
        if (decl->astKind == ASTKind::PROP_DECL) {
            auto propDecl = StaticAs<ASTKind::PROP_DECL>(decl.get());
            for (OwnedPtr<FuncDecl>& funcDecl : propDecl->getters) {
                action(*funcDecl);
            }
            for (OwnedPtr<FuncDecl>& funcDecl : propDecl->setters) {
                action(*funcDecl);
            }
        } else if (decl->astKind != ASTKind::PRIMARY_CTOR_DECL) {
            action(*decl);
        }
    }
}

void AnalyzeMemberDeclAsInternalLinkageInStruct(InheritableDecl& id)
{
    if (!id.IsExportedDecl() && !id.TestAttr(Attribute::C)) {
        id.linkage = Linkage::INTERNAL;
    }
    IterateAllFunctionInStruct(id, [](auto& fd) {
        if (!IsSpecialFunction(fd) && !fd.IsExportedDecl()) {
            MarkFunctionAsInternalLinkage(fd);
        }
    });
    IterateAllVariableInStruct(id, MarkVarDeclAbstractLinkage);
}

void AnalyzeFunctionAsInternalLinkageInExtend(ExtendDecl& ed, bool exportForTest)
{
    bool isExportedExtend = exportForTest || ed.IsExportedDecl();
    ed.linkage = isExportedExtend ? Linkage::EXTERNAL : Linkage::INTERNAL;
    IterateAllFunctionInStruct(ed, [isExportedExtend](auto& fd) {
        // Ignore whether extend is public, to HACK function's linkage for decls used in src exported internal decls.
        bool publicInstance = fd.TestAttr(Attribute::PUBLIC) && !fd.TestAttr(Attribute::STATIC);
        if (!IsSpecialFunction(fd) && (!fd.IsExportedDecl() || (!isExportedExtend && !publicInstance))) {
            MarkFunctionAsInternalLinkage(fd);
        }
    });
}

/**
 * Iterate all functions,
 * for each *internal* function, set it with the internal linkage.
 */
void AnalyzeLinkageBasedOnModifier(Package& pkg, const GlobalOptions& opt)
{
    for (auto& file : pkg.files) {
        if (IsIntrinsicFile(*file)) {
            continue;
        }
        for (auto& decl : file->decls) {
            if (auto vda = DynamicCast<VarDeclAbstract*>(decl.get())) {
                MarkVarDeclAbstractLinkage(*vda);
            } else if (auto fd = DynamicCast<FuncDecl*>(decl.get());
                fd && !IsSpecialFunction(*fd) && !fd->IsExportedDecl()) {
                MarkFunctionAsInternalLinkage(*fd);
            } else if (auto ed = DynamicCast<ExtendDecl*>(decl.get()); ed) {
                AnalyzeFunctionAsInternalLinkageInExtend(*ed, opt.exportForTest);
            } else if (auto id = DynamicCast<InheritableDecl*>(decl.get()); id) {
                AnalyzeMemberDeclAsInternalLinkageInStruct(*id);
            } else if (auto tad = DynamicCast<TypeAliasDecl>(decl.get()); tad) {
                MarkTypeAliasDeclLinkage(*tad);
            }
        }
    }
}

class ExternalLinkageAnalyzer {
public:
    ExternalLinkageAnalyzer(const Package& pkg, bool serializingCommon) : pkg(pkg), serializingCommon(serializingCommon)
    {
    }
    void Run()
    {
        IterateToplevelDecls(pkg, [this](auto& decl) { PerformPublicType(decl); });

        while (!srcExportedDecls.empty() || !exportedTys.empty() || !srcExportedExprs.empty()) {
            AnalyzeExternalLinkageBySrcExportedDecl();
            AnalyzeExternalLinkageByExportedTy();
            AnalyzeExternalLinkageBySrcExportedExpr();
        }
    }

private:
    void PerformPublicType(const OwnedPtr<Decl>& decl);
    void ExportSignatureTypesOfCommonPartDecl(Decl& decl);
    void HandleMemberDeclInTopLevelDecl(Decl& decl);
    // Handle a member whose definition the writer serializes for the common part of a
    // generic declaration. Returns true when the member was handled.
    bool HandleMemberInGenericCommonDecl(Decl& decl);
    void AnalyzeExternalLinkageBySrcExportedDecl();
    void AnalyzeExternalLinkageByExportedTy();
    void AnalyzeExternalLinkageBySrcExportedExpr();
    void HandleMemberDeclsByTy(const InheritableDecl& id);
    // Target of a reference node will not be propDecl,
    // since all propDecl accesses will be rearraged to getter/setter function which belongs to the propDecl.
    void SetTargetLinkage(Ptr<Decl> target)
    {
        if (target->TestAttr(Attribute::IMPORTED)) {
            return;
        }
        if (auto fd = DynamicCast<FuncDecl>(target)) {
            SetFuncTargetLinkage(*fd);
        } else if (auto vd = DynamicCast<VarDecl>(target)) {
            SetVarTargetLinkage(*vd);
        } else if (auto tad = DynamicCast<TypeAliasDecl>(target)) {
            tad->linkage = Linkage::EXTERNAL;
        } else {
            AddExportedTy(target->GetTy());
        }
    }
    void SetFuncTargetLinkage(FuncDecl& fd, bool byTy = false);
    void SetPropTargetLinkage(PropDecl& pd, bool byTy = false);
    void SetVarTargetLinkage(VarDecl& vd, bool byTy = false, bool isConstInCJMP = false);
    void AddSrcExportedDecl(Ptr<Decl> decl)
    {
        if (visitedSrcExportedDecls.count(decl) == 0) {
            srcExportedDecls.emplace(decl);
        }
    }
    void AddSrcExportedExpr(Ptr<Expr> expr)
    {
        srcExportedExprs.emplace(expr);
    }
    void AddExportedTy(ModalTy ty)
    {
        if (visitedExportedTys.count(ty) == 0) {
            exportedTys.emplace(ty);
        }
    }
    void AddAnnotationTargetExpr(const ClassDecl& classDecl)
    {
        for (auto& anno : classDecl.annotations) {
            if (anno->kind == AnnotationKind::ANNOTATION) {
                for (auto& arg : anno->args) {
                    AddSrcExportedExpr(arg->expr);
                }
            }
        }
    }
    const Package& pkg;
    // True for the common part of a CJMP package (compiled with '--output-type=chir'),
    // i.e. exactly when the .cjo writer has 'serializingCommon' set.
    const bool serializingCommon;
    std::unordered_set<Ptr<Decl>> srcExportedDecls; // Include FuncDecl and VarDecl.
    std::unordered_set<ModalTy> exportedTys;
    std::unordered_set<Ptr<Expr>> srcExportedExprs;
    std::unordered_set<Ptr<Decl>> visitedSrcExportedDecls;
    std::unordered_set<ModalTy> visitedExportedTys;
};

/**
 * Because instance member variables determine the memory layout of a type, all of its instance member variables
 * should be stored in cjo as long as the type is externally visible.
 * So we should treat the type of the member variable as externally visible and store the latter in the cjo.
 */
inline bool IsMemberInMemLayout(const Decl& member)
{
    CJC_ASSERT(member.outerDecl);
    const auto& id = *member.outerDecl;
    return (id.IsStructOrClassDecl() && member.astKind == ASTKind::VAR_DECL && !member.TestAttr(Attribute::STATIC)) ||
        member.TestAttr(Attribute::ENUM_CONSTRUCTOR);
}

void ExternalLinkageAnalyzer::ExportSignatureTypesOfCommonPartDecl(Decl& decl)
{
    // The writer serializes the semantic type of the declaration even though the
    // declaration itself is not visible outside the package.
    AddExportedTy(decl.GetTy());
    // Only the signature type is walked. A generic constraint is part of it: the
    // generic-type branch of 'AnalyzeExternalLinkageByExportedTy' follows upper bounds,
    // so a private type used as a constraint is exported too. A default-argument
    // expression is not part of the signature, so a nominal type used only there is
    // deliberately not exported here; if the writer serializes the desugar declaration,
    // the declaration drain fills the slot for that type, and otherwise nothing
    // references it.
    // A type alias is serialized through its type node; walking the alias
    // promotes its target the same way an ordinary reference would.
    if (auto tad = DynamicCast<TypeAliasDecl*>(&decl); tad) {
        AddSrcExportedDecl(tad);
    }
}

void ExternalLinkageAnalyzer::PerformPublicType(const OwnedPtr<Decl>& decl)
{
    // A declaration the writer force-exports for the common part is not
    // source-exported, so the modifier analysis left it internal. Its signature
    // is still serialized, and every nominal type reached from it must therefore
    // be exported as well; otherwise the writer reserves a declaration slot for
    // that type and never fills it, producing an invalid .cjo.
    if (IsForceExportedInCommonPart(*decl, serializingCommon)) {
        ExportSignatureTypesOfCommonPartDecl(*decl);
    }
    // The writer serializes every member of an extend in the common part, even
    // members of an internal extend, so their signature types must be exported
    // too. Otherwise the writer fills the slot through FlushPreSavedDecls while
    // Sema keeps the type internal, and the consuming compile aborts while
    // rebuilding the deserialized CHIR (Function::InitBody).
    if (IsCommonPartExtendSerialized(*decl, serializingCommon)) {
        if (auto id = DynamicCast<InheritableDecl*>(decl.get()); id) {
            IterateAllMembersInStruct(*id, [this](Decl& member) { ExportSignatureTypesOfCommonPartDecl(member); });
        }
    }
    if (decl->linkage == Linkage::INTERNAL ||
        (decl->astKind == ASTKind::FUNC_DECL && IsExternalForeign(*decl))) {
        return;
    }
    if (auto vd = DynamicCast<VarDecl>(decl.get()); vd && vd->isConst) {
        AddSrcExportedDecl(vd);
        return;
    }
    if (auto fd = DynamicCast<FuncDecl>(decl.get()); fd && CanBeSrcExported(*fd)) {
        AddSrcExportedDecl(fd);
        return;
    }
    auto id = DynamicCast<InheritableDecl*>(decl.get());
    if (!id) {
        return;
    }
    for (auto& super : id->GetAllSuperDecls()) {
        if (super->TestAttr(Attribute::IMPORTED)) {
            continue;
        }
        AddExportedTy(super->GetTy());
    }

    if (auto classDecl = DynamicCast<ClassDecl>(decl.get())) {
        AddAnnotationTargetExpr(*classDecl);
    }

    IterateAllMembersInStruct(*id, [this](Decl& decl) { HandleMemberDeclInTopLevelDecl(decl); });
}

void ExternalLinkageAnalyzer::HandleMemberDeclInTopLevelDecl(Decl& decl)
{
    // The writer serializes the bodies of the members of a generic declaration in the
    // common part. Walk those bodies here as if the members were source-exported, so the
    // types they use are exported as well. Routing through the Set*TargetLinkage helpers
    // also marks the member and its owning declaration external, which keeps the .cjo and
    // the common .chir in agreement about linkage and mangling.
    if (HandleMemberInGenericCommonDecl(decl)) {
        return;
    }
    if (decl.astKind == ASTKind::PRIMARY_CTOR_DECL) {
        return;
    }
    if (auto fd = DynamicCast<FuncDecl>(&decl)) {
        // The finalizer of a type is special, which determines whether CHIR appends an additional bool member
        // `hasInit` to the type to indicate whether the type has been initialized,
        // so as long as the type is externally visible, the finalizer must be exported.
        if (fd->TestAttr(Attribute::FINALIZER)) {
            MarkFunctionAsExternalLinkage(*fd);
            return;
        }
        if (fd->IsExportedDecl()) {
            AddExportedTy(fd->GetTy());
            if (CanBeSrcExported(*fd)) {
                AddSrcExportedDecl(fd);
            }
        }
        return;
    }
    auto vd = DynamicCast<VarDecl>(&decl);
    if (!vd) {
        return;
    }
    if (IsMemberInMemLayout(*vd)) {
        AddExportedTy(vd->GetTy());
    }
    if (IsInstMemberVarInGenericDecl(*vd)) {
        AddSrcExportedDecl(vd);
    }
    if (!vd->IsExportedDecl()) {
        return;
    }
    AddExportedTy(vd->GetTy());
    if (auto pd = DynamicCast<PropDecl>(vd); pd && (pd->isConst || pd->HasAnno(AnnotationKind::FROZEN))) {
        for (auto& getter : std::as_const(pd->getters)) {
            AddSrcExportedDecl(getter.get());
        }
        for (auto& setter : std::as_const(pd->setters)) {
            AddSrcExportedDecl(setter.get());
        }
    }
}

bool ExternalLinkageAnalyzer::HandleMemberInGenericCommonDecl(Decl& decl)
{
    if (!IsGenericInCommonSerialization(decl, serializingCommon)) {
        return false;
    }
    if (auto fd = DynamicCast<FuncDecl*>(&decl)) {
        SetFuncTargetLinkage(*fd);
        return true;
    }
    // A property never reaches this point: the caller expands it into accessors.
    if (auto vd = DynamicCast<VarDecl*>(&decl)) {
        SetVarTargetLinkage(*vd);
        return true;
    }
    return false;
}

void ExternalLinkageAnalyzer::AnalyzeExternalLinkageBySrcExportedDecl()
{
    while (!srcExportedDecls.empty()) {
        auto decl = *srcExportedDecls.begin();
        visitedSrcExportedDecls.emplace(decl);
        srcExportedDecls.erase(decl);

        auto id = Walker::GetNextWalkerID();
        std::function<VisitAction(Ptr<Node>)> visitor = [this](Ptr<Node> n) {
            if (auto fd = DynamicCast<FuncDecl*>(n)) {
                bool shouldMarkExternal = !IsInternalSrcExportedFunction(*fd);
                if (shouldMarkExternal) {
                    MarkFunctionAsExternalLinkage(*fd);
                }
                if (CanBeSrcExported(*fd)) {
                    AddSrcExportedDecl(fd);
                }
                return VisitAction::WALK_CHILDREN;
            }
            auto target = TypeCheckUtil::GetRealTarget(n->GetTarget());
            if (target == nullptr) {
                return VisitAction::WALK_CHILDREN;
            }
            // If target is TypeAliasDecl, it should be exported too.
            SetTargetLinkage(n->GetTarget());
            SetTargetLinkage(target);
            return VisitAction::WALK_CHILDREN;
        };

        Walker walker(decl, id, visitor);
        walker.Walk();
    }
}

void ExternalLinkageAnalyzer::AnalyzeExternalLinkageBySrcExportedExpr()
{
    std::function<VisitAction(Ptr<Node>)> visitor = [this](Ptr<Node> n) {
        if (auto fd = DynamicCast<FuncDecl*>(n)) {
            bool shouldMarkExternal = !IsInternalSrcExportedFunction(*fd);
            if (shouldMarkExternal) {
                MarkFunctionAsExternalLinkage(*fd);
            }
            if (CanBeSrcExported(*fd)) {
                AddSrcExportedDecl(fd);
            }
            return VisitAction::WALK_CHILDREN;
        }
        auto target = TypeCheckUtil::GetRealTarget(n->GetTarget());
        if (target == nullptr) {
            return VisitAction::WALK_CHILDREN;
        }
        SetTargetLinkage(n->GetTarget());
        SetTargetLinkage(target);
        return VisitAction::WALK_CHILDREN;
    };

    while (!srcExportedExprs.empty()) {
        auto expr = *srcExportedExprs.begin();
        srcExportedExprs.erase(expr);
        auto id = Walker::GetNextWalkerID();
        Walker walker(expr, id, visitor);
        walker.Walk();
    }
}

void ExternalLinkageAnalyzer::AnalyzeExternalLinkageByExportedTy()
{
    while (!exportedTys.empty()) {
        auto ty = *exportedTys.begin();
        visitedExportedTys.emplace(ty);
        exportedTys.erase(ty);
        if (!Ty::IsTyCorrect(ty)) {
            continue;
        }
        if (ty->IsFunc()) {
            auto funcTy = StaticCast<FuncTy*>(ty.Ty());
            for (auto paramTy : std::as_const(funcTy->paramTys)) {
                AddExportedTy(paramTy);
            }
            AddExportedTy(funcTy->retTy);
        } else if (ty->IsGeneric()) {
            auto genTy = StaticCast<GenericsTy*>(ty.Ty());
            for (auto up : std::as_const(genTy->upperBounds)) {
                AddExportedTy(ModalTy{up});
            }
        } else {
            for (auto tyArg : std::as_const(ty->typeArgs)) {
                AddExportedTy(tyArg);
            }
        }

        auto decl = Ty::GetDeclPtrOfTy(ty);
        if (!decl || decl->TestAttr(Attribute::IMPORTED)) {
            continue;
        }
        decl->linkage = Linkage::EXTERNAL;
        if (auto id = DynamicCast<InheritableDecl>(decl)) {
            if (serializingCommon) {
                // A class table written for the common part references its inherited
                // types; they must be exported too, or their slots stay empty.
                for (auto& inherited : std::as_const(id->inheritedTypes)) {
                    AddExportedTy(inherited->GetTy());
                }
            }
            HandleMemberDeclsByTy(*id);
        }
        if (auto ed = DynamicCast<EnumDecl>(decl)) {
            for (auto& ctor : std::as_const(ed->constructors)) {
                if (auto fd = DynamicCast<FuncDecl>(ctor.get())) {
                    SetFuncTargetLinkage(*fd);
                } else if (auto vd = DynamicCast<VarDecl>(ctor.get())) {
                    SetVarTargetLinkage(*vd, true);
                }
            }
        }
    }
}

void ExternalLinkageAnalyzer::HandleMemberDeclsByTy(const InheritableDecl& id)
{
    for (auto& member : id.GetMemberDecls()) {
        const bool isFuncOrProp = member->astKind == ASTKind::FUNC_DECL || member->astKind == ASTKind::PROP_DECL;
        const bool isInstMemberInVTable = isFuncOrProp && member->TestAnyAttr(Attribute::PUBLIC, Attribute::PROTECTED);
        const bool isStaticMemberInVTable =
            isFuncOrProp && !member->TestAttr(Attribute::PRIVATE) && member->TestAttr(Attribute::STATIC);
        const bool isMemberInMemLayout = IsMemberInMemLayout(*member);
        const bool isConstInCJMP = id.TestAnyAttr(Attribute::COMMON, Attribute::SPECIFIC) && member->IsConst();
        if (!isInstMemberInVTable && !isStaticMemberInVTable && !isMemberInMemLayout && !member->IsExportedDecl() &&
            !isConstInCJMP) {
            continue;
        }
        if (auto fd = DynamicCast<FuncDecl>(member.get())) {
            // The finalizer of a type is special, which determines whether CHIR appends an additional bool member
            // `hasInit` to the type to indicate whether the type has been initialized,
            // so as long as the type is externally visible, the finalizer must be exported.
            if (fd->TestAttr(Attribute::FINALIZER)) {
                MarkFunctionAsExternalLinkage(*fd);
            } else {
                SetFuncTargetLinkage(*fd, true);
            }
        } else if (auto pd = DynamicCast<PropDecl>(member.get())) {
            SetPropTargetLinkage(*pd, true);
        } else if (auto vd = DynamicCast<VarDecl>(member.get())) {
            SetVarTargetLinkage(*vd, true, isConstInCJMP);
        }
    }
}

void ExternalLinkageAnalyzer::SetFuncTargetLinkage(FuncDecl& fd, [[maybe_unused]] bool byTy)
{
    if (!IsGlobalOrMember(fd)) {
        return;
    }
    MarkFunctionLinkage(fd, Linkage::EXTERNAL);
    if (CanBeSrcExported(fd) || IsGenericInCommonSerialization(fd, serializingCommon)) {
        AddSrcExportedDecl(&fd);
    }
    AddExportedTy(fd.GetTy());
    if (fd.outerDecl) {
        fd.outerDecl->linkage = Linkage::EXTERNAL;
        if (auto id = DynamicCast<InheritableDecl>(fd.outerDecl)) {
            for (auto& type : std::as_const(id->inheritedTypes)) {
                AddExportedTy(type->GetTy());
            }
        }
    }
    if (auto pd = fd.propDecl) {
        SetPropTargetLinkage(*pd);
    }
}

void ExternalLinkageAnalyzer::SetPropTargetLinkage(PropDecl& pd, bool byTy)
{
    SetVarTargetLinkage(pd, byTy);
    bool canBeSrcExported =
        pd.isConst || pd.HasAnno(AnnotationKind::FROZEN) || IsInDeclWithAttribute(pd, Attribute::GENERIC);
    for (auto& getter : std::as_const(pd.getters)) {
        MarkFunctionLinkage(*getter, Linkage::EXTERNAL);
        if (canBeSrcExported && visitedSrcExportedDecls.count(getter.get()) == 0) {
            AddSrcExportedDecl(getter.get());
        }
    }
    for (auto& setter : std::as_const(pd.setters)) {
        MarkFunctionLinkage(*setter, Linkage::EXTERNAL);
        if (canBeSrcExported && visitedSrcExportedDecls.count(setter.get()) == 0) {
            AddSrcExportedDecl(setter.get());
        }
    }
}

void ExternalLinkageAnalyzer::SetVarTargetLinkage(VarDecl& vd, bool byTy, bool isConstInCJMP)
{
    const bool isPrivateStatic = vd.TestAttr(Attribute::PRIVATE, Attribute::STATIC);
    if (!IsGlobalOrMember(vd) ||
        (byTy && vd.astKind == ASTKind::VAR_DECL && isPrivateStatic && !isConstInCJMP)) {
        return;
    }
    vd.linkage = Linkage::EXTERNAL;
    if (vd.isConst || vd.HasAnno(AnnotationKind::FROZEN) || IsInstMemberVarInGenericDecl(vd) ||
        IsMemberVarShouldBeSrcExported(vd) || IsGenericInCommonSerialization(vd, serializingCommon)) {
        AddSrcExportedDecl(&vd);
    }
    AddExportedTy(vd.GetTy());
    if (vd.outerDecl) {
        vd.outerDecl->linkage = Linkage::EXTERNAL;
        if (auto id = DynamicCast<InheritableDecl>(vd.outerDecl)) {
            for (auto& type : std::as_const(id->inheritedTypes)) {
                AddExportedTy(type->GetTy());
            }
        }
    }
}
} // namespace

/**
 * The term `internal/external` is used at two levels, we should tell the different first to avoid abusing them:
 *   - visibility at the Cangjie level
 *   - linkage at the binary level.
 * The visibility controls whether a package can import an item from another package;
 * while the linkage decides whether symbols in an object file (compiled from a package) can be linked by other files.
 * An item (e.g. function) with external visibility is always with external linkage;
 * however, items with internal visibility may be also with external linkage.
 * In summary,
 * A function can be set as internal (linkage) if it meets one of the following conditions:
 * 1. a top-level function and not marked as `external` (visibility)
 * 2. a method (no matter it's public or private) of an internal (visibility) class or struct
 * 3. a private method of a class/struct (no matter the class/struct is external or not)
 * Note that there exist some corner cases where functions should be *external* (linkage):
 * 1. a function is marked as intrinsic, it's never internal (linkage)
 *    because the compiler may call it directly.
 * 2. a function used by an external (linkage) generic function.
 *    Though the function's visibility is internal, its linkage should be external.
 * 3. Also, some special functions should be external (linkage), e.g., rt$CreateOverflowException_msg.
 * =====
 * The analysis process:
 * 1. mark all functions (satisfying the above conditions) as internal linkage (including generic and normal functions)
 * 2. for each external (linkage) generic functions marked by the first step,
 *    mark all functions used in the function body as external (linkage).
 * =====
 * Example:
 * func foo() {}
 * external func bar<T>() { foo() }
 * `foo` should be internal visibility but external linkage.
 * This example also shows the difference between visibility and linkage.
 * The former means whether a function can be imported and used (from the CangjieLang level);
 * while the latter means whether a function can be linked (from the binary level).
 */
void TypeChecker::TypeCheckerImpl::AnalyzeFunctionLinkage(Package& pkg) const
{
    const auto& opt = ci->invocation.globalOptions;
    AnalyzeLinkageBasedOnModifier(pkg, opt);
    // 'serializingCommon' mirrors the writer's flag: the common part of a CJMP
    // package is exactly the source set compiled with '--output-type=chir'.
    // The predicate is deliberately narrower than the writer's: in a platform
    // compile the writer also sets 'serializingCommon' from 'package->hasCommon'
    // ('PreSaveFullExportDecls'). Those platform-part declaration slots are filled
    // by the writer invariant instead, and promoting them here would change
    // platform-part linkage.
    const bool serializingCommon = opt.outputMode == GlobalOptions::OutputMode::CHIR;
    ExternalLinkageAnalyzer(pkg, serializingCommon).Run();
    IterateToplevelDecls(pkg, [](auto& decl) {
        if (auto id = DynamicCast<InheritableDecl>(decl.get()); id && id->linkage == Linkage::INTERNAL) {
            IterateAllFunctionInStruct(*id, MarkFunctionAsInternalLinkage);
            IterateAllMembersInStruct(*id, [](Decl& decl) {
                if (auto vd = DynamicCast<VarDecl>(&decl)) {
                    vd->linkage = Linkage::INTERNAL;
                }
            });
        }
    });
    // If has same name private decls are non-internal in one package diag error.
    // NOTE: It should be remove when bug of PrivateDecl.ti is fixed.
    //       The identifier for PrivateDecl.ti does not use the file name for differentiation.
    //       The above modifications are incompatible, and the action is postponed.
    std::unordered_map<std::string, Ptr<Decl>> privateDeclMap;
    IterateToplevelDecls(pkg, [this, &privateDeclMap](OwnedPtr<Decl>& decl) {
        if ((decl->IsNominalDecl() || decl->IsBuiltIn()) && decl->TestAttr(Attribute::PRIVATE) &&
            decl->linkage != Linkage::INTERNAL) {
            auto ret = privateDeclMap.emplace(decl->identifier.Val(), decl.get());
            if (!ret.second) {
                auto builder = diag.DiagnoseRefactor(
                    DiagKindRefactor::sema_export_same_private_decl, MakeRange(ret.first->second->identifier));
                builder.AddNote(MakeRange(decl->identifier), "same with private declaration");
            }
        }
    });
}
