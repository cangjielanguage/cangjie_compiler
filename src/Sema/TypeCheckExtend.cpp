// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements extend type check.
 */
#include "SearchSymbol.h"
#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"

#include "cangjie/AST/ASTContext.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/Node.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Sema/TypeManager.h"
#include "cangjie/Utils/CheckUtils.h"
#include "cangjie/Utils/ProfileRecorder.h"

using namespace Cangjie;
using namespace TypeCheckUtil;
using namespace AST;

void TypeChecker::TypeCheckerImpl::CheckExtendGenerics(const ExtendDecl& ed)
{
    bool isMovedCommonED = !ed.TestAttr(Attribute::IMPORTED) && ed.TestAttr(Attribute::FROM_COMMON_PART) &&
        ed.TestAttr(Attribute::COMMON);
    if (!ed.generic || !ed.extendedType->GetTy().IsCorrect() || !ed.extendedType->GetTy()->IsExtendable() ||
        isMovedCommonED) {
        return;
    }
    auto usedGenericTys = GetAllGenericTys(ed.extendedType->DataTy());
    std::vector<std::string> unusedTypes;
    for (auto& it : ed.generic->typeParameters) {
        if (usedGenericTys.count(it->DataTy()) == 0) {
            unusedTypes.emplace_back(it->identifier);
        }
    }
    if (!unusedTypes.empty()) {
        std::string typeStr = " '" + Utils::JoinStrings(unusedTypes, "', '") + "'";
        if (unusedTypes.size() > 1) {
            typeStr = "s" + typeStr; // add suffix 's' for plural.
        }
        diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_generic_must_be_used, *ed.extendedType, typeStr);
    }
}

void TypeChecker::TypeCheckerImpl::CheckExtendedTypeValidity(const Type& extendedType)
{
    if (!extendedType.GetTy().IsCorrect() ||
        (extendedType.GetTy()->IsExtendable() && !extendedType.GetTy()->IsCoreExternType())) {
        return;
    }
    // All other types, and 'std.core.Extern', are not allowed to be extended.
    diag.DiagnoseRefactor(DiagKindRefactor::sema_illegal_extended_type, extendedType, extendedType.GetTy().String());
}

/**
 * Check procedure:
 * 1. Find same interface declaration for the extension. Follow case 'A<T>' will be found.
 * 2. Check whether the default implementation does not depend on external generic parameters is included.
 *
 * interface A<T> {
 *     func foo(): Unit {}
 * }
 * class B {}
 * extend B <: A<Int64> {
 *     // func foo(): Unit {}
 * }
 * extend B <: A<String> {
 *     // func foo(): Unit {} // same signature, should be diag.
 * }
 */
void TypeChecker::TypeCheckerImpl::CheckExtendDupDefImplByDiffTypArgs(
    const std::set<Ptr<ExtendDecl>, CmpNodeByPos>& extendDecls, const ExtendDecl& extend)
{
    std::set<Ptr<Decl>> directlyImplementedInterfaces;
    for (auto e : extendDecls) {
        if (e == &extend) {
            continue;
        }
        for (auto& inhert : e->inheritedTypes) {
            auto inhertDecl = Ty::GetDeclPtrOfTy(inhert->GetTy());
            directlyImplementedInterfaces.emplace(inhertDecl);
        }
    }
    for (auto& inhert : extend.inheritedTypes) {
        auto inhertDecl = Ty::GetDeclPtrOfTy(inhert->GetTy());
        auto found = directlyImplementedInterfaces.find(inhertDecl);
        if (found != directlyImplementedInterfaces.end()) {
            CheckDefImplWithoutOutsideGeneric(*inhertDecl, extend);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckDefImplWithoutOutsideGeneric(Decl& inhertDecl, const ExtendDecl& extend)
{
    auto id = DynamicCast<InterfaceDecl>(&inhertDecl);
    if (!id || !id->generic || id->generic->typeParameters.empty()) {
        return;
    }
    std::vector<ModalTy> outersideGenericParamTys;
    for (auto& tp : id->generic->typeParameters) {
        outersideGenericParamTys.emplace_back(tp->GetTy());
    }
    for (auto& member : id->GetMemberDecls()) {
        if (!member->TestAttr(Attribute::DEFAULT) || !member->GetTy().IsCorrect()) {
            continue;
        }
        auto usedGenericTypeParamTys = member->GetTy()->GetGenericTyArgs();
        bool usedOutersideGeneric = false;
        for (auto& outer : outersideGenericParamTys) {
            if (Utils::In(outer, usedGenericTypeParamTys)) {
                usedOutersideGeneric = true;
                break;
            }
        }
        if (!usedOutersideGeneric) {
            std::string typeName = "extend " + extend.GetTy().String();
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_member_cannot_shadow,
                MakeRange(member->identifier), member->identifier.Val(), typeName);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckExtendInterfaces(
    ModalTy ty, const std::set<Ptr<ExtendDecl>, CmpNodeByPos>& extendDecls)
{
    std::unordered_set<Ptr<InterfaceTy>> inheritInterfaces;
    if (auto extendedDecl = Ty::GetDeclPtrOfTy<InheritableDecl>(ty); extendedDecl) {
        std::vector<DataTy> allSuperTys{};
        for (const auto& inheritedType : extendedDecl->inheritedTypes) {
            if (inheritedType->GetTy()) {
                auto superTys = typeManager.GetAllSuperTys(*inheritedType->GetTy());
                allSuperTys.insert(allSuperTys.end(), superTys.begin(), superTys.end());
            }
        }
        for (const auto& superTy : allSuperTys) {
            if (superTy && superTy->IsInterface()) {
                inheritInterfaces.emplace(RawStaticCast<InterfaceTy*>(superTy.get()));
            }
        }
    }
    std::unordered_map<Ptr<InterfaceTy>, std::set<Ptr<Type>, CmpNodeByPos>> extendInterfaces;
    for (auto& extendDecl : extendDecls) { // Check all extend decls of it.first type.
        if (!extendDecl->extendedType) {
            continue;
        }
        MultiTypeSubst typeMapping;
        if (extendDecl->extendedType->GetTy()) {
            typeMapping = promotion.GetPromoteTypeMapping(ty.Ty(), extendDecl->extendedType->DataTy());
        }
        // Check all implemented interfaces of this extend decl.
        for (const auto& interface : extendDecl->inheritedTypes) {
            auto instantiateTy = typeManager.GetBestInstantiatedTy(interface->GetTy(), typeMapping);
            if (!instantiateTy->IsInterface()) {
                continue;
            }
            auto interfaceTy = RawStaticCast<InterfaceTy*>(instantiateTy.Ty());
            extendInterfaces[interfaceTy].insert(interface.get());
            if (!interfaceTy->decl || interfaceTy->decl->fullPackageName != CORE_PACKAGE_NAME) {
                continue;
            }
            auto name = interfaceTy->decl->identifier.Val();
            // Any and CType cannot be extended. Copyable can be extended only when the extended type is a struct;
            // field copyability is checked later in ModalTypeChecker.
            if (name == "Any" || name == CTYPE_NAME) {
                diag.DiagnoseRefactor(
                    DiagKindRefactor::sema_interface_is_not_extendable, *interface, interfaceTy->decl->identifier);
            } else if (name == COPY_NAME) {
                if (!Is<StructTy>(ty.Ty())) {
                    diag.DiagnoseRefactor(DiagKindRefactor::sema_illegal_copy_type_usage, *interface);
                }
            }
        }
    }
    std::set<Ptr<InterfaceTy>, CmpTyByName> keys;
    std::for_each(extendInterfaces.begin(), extendInterfaces.end(), [&keys](auto& it) { keys.emplace(it.first); });
    for (auto interfaceTy : keys) {
        // Duplicated with extended type or duplicated with other extends.
        auto& typeSet = extendInterfaces[interfaceTy];
        if (inheritInterfaces.count(interfaceTy) > 0 || typeSet.size() > 1) {
            // When multiple interfaces are implemented repeatedly, only diagnose at the last implementation position.
            // The pre-process ensures that the size of typeSet is at least 1.
            CJC_ASSERT(!typeSet.empty());
            const auto type = *typeSet.crbegin();
            if (!type->TestAttr(Attribute::IMPORTED)) {
                diag.DiagnoseRefactor(
                    DiagKindRefactor::sema_extend_duplicate_interface, *type, interfaceTy->String(), ty.String());
            }
        }
    }
}

// Do check interface implementation of the special extended version.
// eg: Line 1: interface I<T> {}
//     Line 2: class A<K> {}
//     Line 3: extend A<String> <: I<String> {}
//     Line 4: extend<T> A<T> <: I<T> {}
//     They might get the same instantiation version: 'A<String> <: I<String>', this is illeage in spec.
void TypeChecker::TypeCheckerImpl::CheckSpecializationExtend(const InheritableDecl& extendedDecl,
    const ExtendDecl& extendDecl, const std::set<Ptr<ExtendDecl>, CmpNodeByPos> otherExtendDecls)
{
    // Only check specialized versions of generic types. Only Line 3 will be checked.
    if (extendedDecl.GetTy() && !extendedDecl.GetTy()->HasGeneric()) {
        return;
    }
    // Get typemapping from 'class A<K>'(in Line 2) to 'extend A<String>'(in Line 3), it should return K |-> String.
    auto orig2specMapping = GenerateTypeMapping(extendedDecl, extendDecl.extendedType->GetTy()->TyArgs());

    // Check if type definition is 'class A<T> <: I<T>'. The super interface will be instantiated as 'I<String>'.
    CheckSpecializationExtendDupImstantation(extendedDecl.DataTy(), extendDecl, extendedDecl, orig2specMapping, true);

    // Check with other generic extend declarations.
    for (auto ed : otherExtendDecls) {
        // Exclude all non-generic declaration.
        if (!ed->GetTy() || !ed->GetTy()->HasGeneric()) {
            continue;
        }
        // Get typemapping from 'class A<K>'(in Line 2) to 'extend<T> A<T>'(in line 4), it should return K |-> T.
        auto orig2genericMapping = GenerateTypeMapping(extendedDecl, ed->extendedType->GetTy()->TyArgs());
        TypeSubst instantMapping;
        bool needCheck = true;
        for (const auto& typeArg : extendedDecl.GetTy()->TyArgs()) {
            auto tyArgGen = StaticCast<GenericsTy*>(typeArg);
            auto mapping = GenerateTypeMappingByTy(orig2genericMapping[tyArgGen], orig2specMapping[tyArgGen]);
            for (auto m : mapping) {
                auto found = instantMapping.emplace(m);
                // If the same generic T maps to different types, the two extends must not conflict.
                // if 'T |-> TypeA' and 'T |-> TypeB', 'extend A<TypeA, TypeB>' and 'extend A<T, T>' must not conflict.
                if (!found.second && found.first->second != m.second) {
                    needCheck = false;
                    break;
                }
            }
        }
        if (needCheck) {
            CheckSpecializationExtendDupImstantation(extendedDecl.DataTy(), extendDecl, *ed, instantMapping);
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckSpecializationExtendDupImstantation(DataTy extendedDeclTy,
    const ExtendDecl& compareExtend, const InheritableDecl& beComparedDecl, const TypeSubst& instantMapping,
    const bool checkParent)
{
    // 'compareExtend' is Specialized Version, 'beComparedDecl' is Generic Version.
    for (auto& compareSuperInterface : compareExtend.inheritedTypes) {
        if (!compareSuperInterface || compareSuperInterface->GetTy()->HasGeneric() ||
            compareSuperInterface->GetTy()->typeArgs.empty()) {
            continue;
        }
        std::unordered_set<DataTy> allSuperTys{};
        for (const auto& inheritedType : beComparedDecl.inheritedTypes) {
            if (!inheritedType->GetTy()) {
                continue;
            }
            if (checkParent) {
                allSuperTys.merge(typeManager.GetAllSuperTys(*inheritedType->GetTy()));
            } else {
                allSuperTys.emplace(inheritedType->DataTy());
            }
        }
        for (auto& beComparedSuperInterfaceTy : allSuperTys) {
            if (!beComparedSuperInterfaceTy || beComparedSuperInterfaceTy->kind != TypeKind::TYPE_INTERFACE ||
                !beComparedSuperInterfaceTy->HasGeneric()) {
                continue;
            }
            auto instantTy = typeManager.GetInstantiatedTy(beComparedSuperInterfaceTy, instantMapping);
            if (instantTy != compareSuperInterface->DataTy()) {
                continue;
            }
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_duplicate_interface,
                *compareSuperInterface, compareSuperInterface->GetTy().String(), extendedDeclTy->String());
            builder.AddNote(MakeRange(beComparedDecl.begin, beComparedDecl.end),
                "it may be an instantiated version of the following declaration");
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckAllExtendInterface()
{
    Utils::ProfileRecorder recorder("PreCheck", "PreCheckAllExtendInterface");
    // Check extend decls of primitive types in stable order.
    std::set<DataTy, CmpTyByName> keys;
    std::for_each(typeManager.builtinTyToExtendMap.begin(), typeManager.builtinTyToExtendMap.end(),
        [&keys](auto& it) { keys.emplace(it.first); });
    for (auto ty : keys) {
        CJC_ASSERT(ty);
        auto& extends = typeManager.builtinTyToExtendMap[ty];
        std::set<Ptr<ExtendDecl>, CmpNodeByPos> ordered(extends.begin(), extends.end());
        CheckExtendInterfaces(ty, ordered);
        // The CPointer type is a generic type and can be extended by users. It need to be checked for duplicate
        // implementations of the specialized version.
        if (ty->IsPointer()) {
            auto extendDeclInCore = std::find_if(ordered.begin(), ordered.end(),
                [](const Ptr<ExtendDecl> e) { return e->fullPackageName == "std.core"; });
            for (auto ed : ordered) {
                if (extendDeclInCore == ordered.end() || ed == *extendDeclInCore) {
                    continue;
                }
                CheckSpecializationExtend(**extendDeclInCore, *ed, ordered);
            }
        }
    }
    // Check extend decls of class/struct/enum in stable order.
    auto extendedDecls = typeManager.GetAllExtendedDecls();
    std::set<Ptr<const InheritableDecl>, CmpNodeByPos> declKeys(extendedDecls.begin(), extendedDecls.end());
    for (auto decl : declKeys) {
        CJC_ASSERT(decl->GetTy());
        auto extends = typeManager.GetDeclExtends(*decl);
        std::set<Ptr<ExtendDecl>, CmpNodeByPos> ordered(extends.begin(), extends.end());
        CheckExtendInterfaces(decl->DataTy(), ordered);
        for (auto ed : ordered) {
            CheckSpecializationExtend(*decl, *ed, ordered);
        }
    }
}

void TypeChecker::TypeCheckerImpl::PreCheckExtend(ASTContext& ctx, ExtendDecl& ed)
{
    // Need put after TypeAlias circle check.
    if (ed.extendedType) {
        auto decl = Ty::GetDeclOfTy(ed.extendedType->GetTy());
        if (decl && decl->TestAttr(Attribute::C)) {
            diag.DiagnoseRefactor(
                DiagKindRefactor::sema_c_type_cannot_extend_interface, *ed.extendedType.get(), decl->identifier);
        }
        ed.SetTy(ed.extendedType->GetTy());
    }
    // Check implemented interfaces.
    for (auto it = ed.inheritedTypes.begin(); it != ed.inheritedTypes.end();) {
        if (!(*it)->GetTy().IsCorrect() || (*it)->TyKind() != TypeKind::TYPE_INTERFACE) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_not_interface, *(*it));
            ctx.DeleteInvertedIndexes(it->get());
            it->reset();
            it = ed.inheritedTypes.erase(it);
        } else {
            ++it;
        }
    }
    SetExtendExternalAttr(ctx, ed);
    // A declaration carrying '@ArkTS' is the ArkTS-side object and has no
    // extend form. Both refusals mark the extend broken, so only the first
    // applicable one is reported.
    RejectArkTSDeclExtend(ed);
    // An extend cannot be the user-side implementation of a prepared foreign
    // interface; only the generated implementation class may implement it.
    RejectArkTSForeignInterfaceExtend(ed);
    CheckExtendedTypeValidity(*ed.extendedType);
}

// An extend targets a Cangjie type; a declaration carrying '@ArkTS' is the
// ArkTS-side object instead, and an extend would add members the ArkTS side
// cannot see. The extended type is already resolved here. A target that is
// itself refused is not reported twice.
void TypeChecker::TypeCheckerImpl::RejectArkTSDeclExtend(ExtendDecl& ed)
{
    if (ed.TestAttr(Attribute::IS_BROKEN) || !ed.extendedType) {
        return;
    }
    auto extendedDecl = Ty::GetDeclOfTy(ed.extendedType->GetTy());
    if (!extendedDecl || extendedDecl->TestAttr(Attribute::IS_BROKEN)) {
        return;
    }
    // The marker attribute covers declarations whose annotation was consumed
    // by preparation; both spellings mean the declaration is ArkTS-side.
    if (!extendedDecl->HasAnno(AnnotationKind::ARKTS) && !extendedDecl->TestAttr(Attribute::ARKTS)) {
        return;
    }
    diag.DiagnoseRefactor(DiagKindRefactor::sema_arkts_decl_cannot_be_extended, ed, extendedDecl->identifier.Val());
    ed.EnableAttr(Attribute::IS_BROKEN);
}

namespace {
inline bool IsExtendedASTKind(const Type& ty)
{
    return ty.astKind == ASTKind::REF_TYPE || ty.astKind == ASTKind::QUALIFIED_TYPE ||
        ty.astKind == ASTKind::PRIMITIVE_TYPE || ty.astKind == ASTKind::OPTION_TYPE;
}

void UpdateExtendMap(TypeManager& typeManager, const std::unordered_set<Ptr<AST::ExtendDecl>>& extends)
{
    // Ensure two maps are cleared correctly: `builtinTyToExtendMap` and `declToExtendMap`.
    // For multi package compilation case: clear once for all the packages.
    // For single package or file compilation case: clear right before invocation of this function is OK.
    for (const auto& extendDecl : extends) {
        CJC_NULLPTR_CHECK(extendDecl);
        if (extendDecl->isInMacroCall || !extendDecl->extendedType || extendDecl->specificImplementation) {
            // The extendDecl in macrocall is only for lsp, and does not need to be updated.
            // The common extend with specificImplementation is skipped because its specific version already exists.
            continue;
        }
        auto extendTy = extendDecl->extendedType->DataTy();
        if (!Ty::IsTyCorrect(extendTy) || !extendTy->IsExtendable() || !IsExtendedASTKind(*extendDecl->extendedType)) {
            continue;
        }
        for (auto& interfaceType : extendDecl->inheritedTypes) {
            CJC_NULLPTR_CHECK(interfaceType);
            if (interfaceType->GetTy().IsCorrect() && interfaceType->GetTy()->IsClassLike()) {
                StaticCast<ClassLikeTy&>(*interfaceType->DataTy()).directSubtypes.emplace(extendTy);
            }
        }
        // extendTy is a built-in type
        if (extendTy->IsBuiltin()) {
            extendTy = typeManager.GetTyForExtendMap(*extendTy);
            if (typeManager.builtinTyToExtendMap.find(extendTy) == typeManager.builtinTyToExtendMap.end()) {
                typeManager.builtinTyToExtendMap[extendTy] = {};
            }
            typeManager.builtinTyToExtendMap[extendTy].emplace(extendDecl);
            continue;
        }
        // extendTy is not a built-in type
        auto decl = Ty::GetDeclPtrOfTy<InheritableDecl>(extendTy);
        if (decl == nullptr) {
            continue;
        }
        if (typeManager.declToExtendMap.find(decl) == typeManager.declToExtendMap.end()) {
            typeManager.declToExtendMap[decl] = {};
        }
        typeManager.declToExtendMap[decl].emplace(extendDecl);
        for (auto& interfaceType : extendDecl->inheritedTypes) {
            auto id = Ty::GetDeclPtrOfTy(interfaceType->GetTy());
            if (id == nullptr) {
                continue;
            }
            auto interface = RawStaticCast<InterfaceDecl*>(id);
            interface->subDecls.emplace(decl);
        }
    }
}
} // namespace

void TypeChecker::TypeCheckerImpl::BuildExtendMap(ASTContext& ctx)
{
    std::unordered_set<Ptr<ExtendDecl>> allExtends;
    // Collect current package's source extends.
    auto syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::EXTEND_DECL, Sort::posAsc);
    for (auto& sym : syms) {
        if (auto ed = AST::As<ASTKind::EXTEND_DECL>(sym->node); ed) {
            allExtends.emplace(ed);
            PreCheckExtend(ctx, *ed);
        }
    }
    // The matching of `common/specific extend` depends on the resolved symbol type.
    // Here is the first step after resolving the final symbol type, and also the first step in processing extendDecl.
    mpImpl->PrepareTypeCheck4CJMPExtension(*ci, scopeManager, ctx, allExtends);
    UpdateExtendMap(typeManager, allExtends);
}

void TypeChecker::TypeCheckerImpl::BuildImportedExtendMap()
{
    Utils::ProfileRecorder recorder("PreCheck", "BuildImportedExtendMap");
    std::unordered_set<Ptr<ExtendDecl>> allExtends;
    // Collect all imported extends.
    auto emplaceExtend = [&allExtends](const OwnedPtr<Decl>& decl) {
        if (auto ed = DynamicCast<ExtendDecl*>(decl.get())) {
            allExtends.emplace(ed);
        }
    };
    // Must collect all packages' extend, even invisible macro packages.
    auto pkgs = importManager.GetAllImportedPackages(true);
    for (auto& pkg : pkgs) {
        if (pkg->srcPackage->TestAttr(Attribute::IMPORTED)) {
            IterateToplevelDecls(*pkg->srcPackage, emplaceExtend);
        }
    }
    UpdateExtendMap(typeManager, allExtends);
}

void TypeChecker::TypeCheckerImpl::CheckExtendRules(const ASTContext& ctx)
{
    if (ctx.curPackage->TestAttr(Attribute::IMPORTED)) {
        return; // OrphanRule and generic consistency check can be ignored for imported package.
    }
    std::vector<Symbol*> syms = SearchSymbol::GetSymsByASTKind(ctx, ASTKind::EXTEND_DECL, Sort::posAsc);
    for (auto& sym : syms) {
        auto extendDecl = As<ASTKind::EXTEND_DECL>(sym->node);
        bool invalid =
            extendDecl == nullptr || !extendDecl->extendedType || !extendDecl->extendedType->GetTy().IsCorrect();
        if (invalid) {
            continue;
        }
        CheckExtendOrphanRule(ctx, *extendDecl);
        CheckExtendGenerics(*extendDecl);
    }
}

void TypeChecker::TypeCheckerImpl::CheckImmutableInheritance(const Type& inheritedType, const Decl& ed)
{
    if (!ed.GetTy().IsCorrect() || !ed.GetTy()->IsImmutableType()) {
        return;
    }
    auto target = Ty::GetDeclPtrOfTy(inheritedType.GetTy());
    if (!target || target->astKind != ASTKind::INTERFACE_DECL || target->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
        return;
    }
    auto id = StaticCast<InterfaceDecl>(target);
    for (auto& member : id->GetMemberDecls()) {
        if (auto fd = DynamicCast<FuncDecl>(member.get());
            fd && !ed.GetTy()->IsEnum() && IsIndexAssignmentOperator(*fd)) {
            auto builder =
                diag.DiagnoseRefactor(DiagKindRefactor::sema_interface_is_not_extendable, ed, id->identifier);
            builder.AddNote("interface '" + id->identifier + "' contains index assignment operator '[]'");
            return;
        }
        if (member->astKind == ASTKind::PROP_DECL && member->TestAttr(Attribute::MUT)) {
            auto builder =
                diag.DiagnoseRefactor(DiagKindRefactor::sema_interface_is_not_extendable, ed, id->identifier);
            builder.AddNote("interface '" + id->identifier + "' contains mutable member '" + member->identifier + "'");
            return;
        }
    }
    for (auto& it : id->inheritedTypes) {
        CheckImmutableInheritance(*it, ed);
    }
}

void TypeChecker::TypeCheckerImpl::CheckExtendDecl(ASTContext& ctx, ExtendDecl& ed)
{
    if (ed.TestAttr(Attribute::IS_CHECK_VISITED)) {
        return;
    }
    ed.EnableAttr(Attribute::IS_CHECK_VISITED);

    // Do type legality check for extend type.
    CJC_NULLPTR_CHECK(ed.extendedType);
    Synthesize({ctx, SynPos::NONE}, ed.extendedType.get());
    Ptr<Decl> extendedDecl = ed.extendedType->GetTarget();
    // Check implemented interfaces.
    for (auto it = ed.inheritedTypes.begin(); it != ed.inheritedTypes.end();) {
        if (!Synthesize({ctx, SynPos::NONE}, it->get()).IsCorrect()) {
            ctx.DeleteInvertedIndexes(it->get());
            it->reset();
            it = ed.inheritedTypes.erase(it);
        } else {
            if (extendedDecl) {
                CheckInheritanceRestrictions(*extendedDecl, **it);
            }
            CheckImmutableInheritance(**it, ed);
            ++it;
        }
    }
    for (auto& m : ed.members) {
        Synthesize({ctx, SynPos::NONE}, m.get());
        if (ed.GetTy() && ed.GetTy()->IsImmutableType()) {
            if (auto fd = DynamicCast<FuncDecl*>(m.get());
                fd && !ed.GetTy()->IsEnum() && IsIndexAssignmentOperator(*fd)) {
                auto fdIdRange = MakeRange(fd->identifier);
                diag.DiagnoseRefactor(
                    DiagKindRefactor::sema_immutable_type_extend_assignment_index_operator, *fd, fdIdRange);
            }
            if (auto pd = DynamicCast<PropDecl*>(m.get()); pd && pd->isVar) {
                auto mutDecl = TypeCheckUtil::FindModifier(*pd, TokenKind::MUT);
                CJC_ASSERT(mutDecl);
                if (mutDecl) {
                    (void)diag.DiagnoseRefactor(DiagKindRefactor::sema_immutable_type_illegal_property, *mutDecl);
                }
            }
        }
    }
    if (auto inhertDecl = DynamicCast<InheritableDecl>(extendedDecl)) {
        auto extends = typeManager.GetDeclExtends(*inhertDecl);
        std::set<Ptr<ExtendDecl>, CmpNodeByPos> ordered(extends.begin(), extends.end());
        CheckExtendDupDefImplByDiffTypArgs(ordered, ed);
    }
}

namespace {
struct ImplementedInterfaces {
    std::unordered_set<DataTy> all;
    std::unordered_set<DataTy> checkedForDuplicates;
};

ImplementedInterfaces CollectImplementedInterfaces(
    TypeManager& typeManager, const ASTContext& ctx, const ExtendDecl& ed, Ptr<InheritableDecl> extendedTypeTarget)
{
    ImplementedInterfaces interfaces;
    if (extendedTypeTarget && extendedTypeTarget->GetTy()) {
        interfaces.all = typeManager.GetAllSuperTys(*extendedTypeTarget->GetTy(), {}, false);
    }
    // CheckExtendInterfaces diagnoses duplicates from the type declaration and extensions of this type.
    interfaces.checkedForDuplicates = interfaces.all;
    auto extends = extendedTypeTarget ? CollectAllRelatedExtends(typeManager, *extendedTypeTarget)
                                      : typeManager.GetAllExtendsByTy(*ed.extendedType->GetTy());
    for (const auto& extend : extends) {
        if (extend->fullPackageName == ctx.fullPackageName) {
            continue;
        }
        const bool sameType = Ty::GetDeclPtrOfTy<InheritableDecl>(extend->GetTy()) == extendedTypeTarget;
        // Compare interfaces using the current extension's type parameters.
        TypeSubst typeMapping = InverseMapping(GenerateTypeMapping(ed, extend->GetTy()->TyArgs()));
        for (const auto& inheritedType : extend->inheritedTypes) {
            if (!inheritedType->GetTy()) {
                continue;
            }
            if (sameType) {
                auto directTy = typeManager.GetInstantiatedTy(inheritedType->DataTy(), typeMapping);
                interfaces.checkedForDuplicates.insert(directTy);
            }
            for (auto superTy : typeManager.GetAllSuperTys(*inheritedType->GetTy())) {
                interfaces.all.insert(typeManager.GetInstantiatedTy(superTy, typeMapping));
            }
        }
    }
    return interfaces;
}
} // namespace

void TypeChecker::TypeCheckerImpl::CheckExtendOrphanRule(const ASTContext& ctx, ExtendDecl& ed)
{
    CJC_ASSERT(ed.extendedType && ed.extendedType->GetTy());
    auto extendedTypeTarget = Ty::GetDeclPtrOfTy<InheritableDecl>(ed.extendedType->GetTy());
    bool isImportedExtendedType = (extendedTypeTarget && extendedTypeTarget->fullPackageName != ctx.fullPackageName) ||
        ed.extendedType->GetTy()->IsBuiltin();
    if (!isImportedExtendedType || ed.inheritedTypes.empty()) {
        return;
    }
    const auto implemented = CollectImplementedInterfaces(typeManager, ctx, ed, extendedTypeTarget);
    std::set<ModalTy, CmpTyByNameModal> externalDecls = {};
    for (const auto& inheritedType : ed.inheritedTypes) {
        if (!inheritedType->GetTy()) {
            continue;
        }
        auto allSuperTys = typeManager.GetAllSuperTys(*inheritedType->GetTy());
        for (auto& ty : allSuperTys) {
            auto decl = Ty::GetDeclPtrOfTy(ty);
            // An existing extension through a subinterface only exempts ancestors of the named interface.
            const auto& exempt = ty == inheritedType->DataTy() ? implemented.checkedForDuplicates : implemented.all;
            if (decl && decl->fullPackageName != ctx.fullPackageName && exempt.count(ty) == 0) {
                externalDecls.insert(ty);
            }
        }
    }
    // Report errors.
    if (!externalDecls.empty()) {
        std::string extendedType =
            extendedTypeTarget ? extendedTypeTarget->identifier.Val() : ed.extendedType->GetTy().String();
        DiagnosticBuilder diagnose = diag.DiagnoseRefactor(DiagKindRefactor::sema_type_cannot_extend_imported_interface,
            *ed.extendedType, extendedTypeTarget ? "imported" : "primitive", extendedType);
        diagnose.AddNote("used external interface: " + Ty::GetModalTypesToStr(externalDecls, " "));
    }
}

void TypeChecker::TypeCheckerImpl::SetExtendExternalAttr(const ASTContext& ctx, ExtendDecl& ed)
{
    // Check import and export.
    Ptr<Decl> extendedTypeTarget = Ty::GetDeclPtrOfTy(ed.extendedType->GetTy());
    if (!extendedTypeTarget) {
        extendedTypeTarget = TypeCheckUtil::GetRealTarget(ed.extendedType->GetTarget());
    }
    if ((extendedTypeTarget == nullptr || extendedTypeTarget->TestAttr(Attribute::IMPORTED)) &&
        ed.inheritedTypes.empty()) {
        // direct extend of built-in type or imported type is visible in defined package but not exported.
        // So do not add attribute for this kind of extend.
        return;
    }
    // If extension and extended type declare in same package, extension's external attr decided on both extended type
    // and generic upperbound type.
    // If not, extension's external attr decided on both of inhert interface and generic upperbound type.
    // NOTE: 'public' was added for decl with 'sealed' in 'DeclAttributeChecker'.
    auto accessLevel = extendedTypeTarget == nullptr ? AccessLevel::PUBLIC : GetAccessLevel(*extendedTypeTarget);
    if (ed.generic) {
        for (auto& tp : ed.generic->genericConstraints) {
            for (auto& up : tp->upperBounds) {
                // If upperbound is alias type, the extend decl access level should be less than or equal to the access
                // level of the alias decl. However, due to compatibility issues, the actual type is used here.
                Ptr<Decl> decl = TypeCheckUtil::GetRealTarget(up->GetTarget());
                if (decl == nullptr) {
                    continue;
                }
                auto upperboundAccessLevel = GetAccessLevel(*decl);
                if (upperboundAccessLevel < accessLevel) {
                    accessLevel = upperboundAccessLevel;
                }
            }
        }
    }
    if ((extendedTypeTarget != nullptr && extendedTypeTarget->fullPackageName != ctx.fullPackageName) ||
        (extendedTypeTarget == nullptr && "std.core" != ctx.fullPackageName)) {
        auto interfaceAccessLevelFinal = AccessLevel::PRIVATE;
        // Different package. Extension visible as same as max of all inherited type.
        for (auto& interface : ed.inheritedTypes) {
            Ptr<Decl> decl = interface->GetTarget();
            if (decl == nullptr) {
                return;
            }
            auto interfaceAccessLevel = GetAccessLevel(*decl);
            if (interfaceAccessLevelFinal < interfaceAccessLevel) {
                interfaceAccessLevelFinal = interfaceAccessLevel;
            }
        }
        accessLevel = accessLevel < interfaceAccessLevelFinal ? accessLevel : interfaceAccessLevelFinal;
    }
    ed.EnableAttr(GetAttrByAccessLevel(accessLevel));
}

void TypeChecker::TypeCheckerImpl::CheckExtendField(const ASTContext& ctx, MemberAccess& ma)
{
    ma.SetTy({TypeManager::GetInvalidTy()}); // Ty will be set to valid if non-error happens.
    CJC_NULLPTR_CHECK(ma.curFile);
    std::vector<Ptr<Decl>> targets = ExtendFieldLookup(ctx, *ma.curFile, ma.baseExpr->DataTy(), ma.field);
    if (!FilterAndCheckTargetsOfNameAccess(ctx, ma, targets)) {
        return;
    }
    auto target = GetAccessibleDecl(ctx, ma, targets);
    ReplaceTarget(&ma, target ? target : targets[0]);
    AddFuncTargetsForMemberAccess(ma, targets);
}
