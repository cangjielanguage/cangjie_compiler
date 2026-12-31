// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements inheritance checking of structure declarations.
 */
#include "StructInheritanceChecker.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <queue>
#include <unordered_set>

#include "cangjie/AST/Node.h"
#include "cangjie/AST/Types.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/AST/Walker.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Sema/TestManager.h"
#include "cangjie/Sema/TypeManager.h"
#include "cangjie/Utils/ProfileRecorder.h"

#include "Diags.h"
#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"
#include "NativeFFI/Java/TypeCheck/InheritanceChecker.h"
#include "NativeFFI/ObjC/TypeCheck/OCStructInheritanceCheckerImpl.h"
#include "CJMP/MPTypeCheckerImpl.h"

using namespace Cangjie;
using namespace AST;
using namespace Sema;
using namespace TypeCheckUtil;

namespace {
/** Remove members which cannot be inherited. */
void RemoveMembersShouldNotInherit(MemberMap& members)
{
    for (auto it = members.begin(); it != members.end();) {
        it = it->second.decl->TestAttr(Attribute::PRIVATE) ? members.erase(it) : ++it;
    }
}

// A free type parameter can still match, but substitution cannot change the
// nominal declaration or the arity of an already constructed type.
bool CannotMatchArgument(DataTy expected, DataTy actual)
{
    if (!Ty::IsTyCorrect(expected) || !Ty::IsTyCorrect(actual) || expected->IsGeneric() || actual->IsGeneric()) {
        return false;
    }
    if (!expected->HasGeneric() && !actual->HasGeneric()) {
        return expected != actual;
    }
    if (expected->kind != actual->kind) {
        return true;
    }
    if (expected->IsNominal() && Ty::GetDeclPtrOfTy(expected) != Ty::GetDeclPtrOfTy(actual)) {
        return true;
    }
    const auto& left = expected->TyArgs();
    const auto& right = actual->TyArgs();
    return left.size() != right.size() || !std::equal(left.begin(), left.end(), right.begin(),
        [](DataTy a, DataTy b) { return !CannotMatchArgument(a, b); });
}

bool HasConflictingFixedArguments(const ExtendDecl& ed, const std::vector<DataTy>& actual)
{
    if (!ed.extendedType || !ed.extendedType->GetTy().IsCorrect()) {
        return false;
    }
    const auto& expected = ed.extendedType->GetTy()->TyArgs();
    if (expected.size() != actual.size()) {
        return false;
    }
    for (size_t i = 0; i < actual.size(); ++i) {
        if (CannotMatchArgument(expected[i], actual[i])) {
            return true;
        }
    }
    return false;
}

// An open superclass may still have a fixed argument that rules out an extension.
// Defer only bounds whose subject or upper bound still depends on a type parameter.
bool IsInapplicableExtension(TypeManager& tm, ExtendDecl& ed, Ty& base)
{
    if (!base.HasGeneric()) {
        return !tm.CheckGenericDeclInstantiation(&ed, base.TyArgs());
    }
    if (HasConflictingFixedArguments(ed, base.TyArgs())) {
        return true;
    }
    auto generic = ed.GetGeneric();
    if (!generic || generic->genericConstraints.empty()) {
        return false;
    }
    auto mapping = GenerateTypeMapping(ed, base.TyArgs());
    for (const auto& constraint : generic->genericConstraints) {
        if (!constraint || !constraint->type || !constraint->type->GetTy().IsCorrect()) {
            continue;
        }
        auto subject = tm.GetInstantiatedTy(constraint->type->DataTy(), mapping);
        if (!Ty::IsTyCorrect(subject) || subject->HasGeneric()) {
            continue;
        }
        for (const auto& bound : constraint->upperBounds) {
            if (!bound || !bound->GetTy().IsCorrect()) {
                continue;
            }
            auto upper = tm.GetInstantiatedTy(bound->DataTy(), mapping);
            if (Ty::IsTyCorrect(upper) && !upper->HasGeneric() && !tm.IsSubtype(subject, upper)) {
                return true;
            }
        }
    }
    return false;
}

// An intermediate generic class can cache members from an ancestor's conditional extension.
// Recheck them for the concrete superclass without modifying the shared member cache.
void RemoveInapplicableAncestorMembers(TypeManager& typeManager, MemberMap& members, Ty& baseTy)
{
    MultiTypeSubst mapping;
    Utils::EraseIf(members, [&](const auto& entry) {
        auto ed = DynamicCast<ExtendDecl*>(entry.second.decl->outerDecl);
        if (!ed || !ed->extendedType) {
            return false;
        }
        auto target = GetRealTarget(ed->extendedType->GetTarget());
        if (!target || !target->GetTy().IsCorrect() || !target->GetTy()->HasGeneric()) {
            return false;
        }
        if (mapping.empty()) {
            typeManager.GenerateGenericMapping(mapping, baseTy);
        }
        auto actual = typeManager.GetInstantiatedTys(target->GetTy(), mapping);
        return !actual.empty() && std::all_of(actual.begin(), actual.end(), [&](auto ty) {
            return ty.IsCorrect() && IsInapplicableExtension(typeManager, *ed, *ty);
        });
    });
}

/** Remove members which is only visible in defined package. */
void RemoveInvisibleMember(MemberMap& members, const std::string& currentPkg)
{
    for (auto it = members.cbegin(); it != members.cend();) {
        CJC_NULLPTR_CHECK(it->second.decl);
        it = IsInheritedMemberVisible(*it->second.decl, currentPkg) ? ++it : members.erase(it);
    }
}

bool AreFuncParameterNameIdentical(const FuncDecl& parent, const FuncDecl& child)
{
    CJC_NULLPTR_CHECK(parent.funcBody->paramLists[0]);
    CJC_NULLPTR_CHECK(child.funcBody->paramLists[0]);
    auto& parentParams = parent.funcBody->paramLists[0]->params;
    auto& childParams = child.funcBody->paramLists[0]->params;
    CJC_ASSERT(parentParams.size() == childParams.size());
    for (size_t i = 0; i < parentParams.size(); ++i) {
        auto& parentParam = parentParams[i];
        auto& childParam = childParams[i];
        CJC_NULLPTR_CHECK(parentParam);
        CJC_NULLPTR_CHECK(childParam);
        if (parentParam->isNamedParam != childParam->isNamedParam) {
            return false;
        }
        if (parentParam->isNamedParam && parentParam->identifier != childParam->identifier) {
            return false;
        }
    }
    return true;
}

void DiagnoseAbstractInterfaceOverride(DiagnosticEngine& diag, const Decl& member, const Decl& child)
{
    auto type = DeclKindToString(member);
    auto builder = diag.Diagnose(
        child, DiagKind::sema_invalid_override_or_redefine_member_in_interface, type, child.identifier.Val(), type);
    auto owner = DynamicCast<InterfaceDecl>(member.outerDecl);
    if (owner) {
        builder.AddNote(member, "cannot override non-abstract member in interface '" + owner->identifier.Val() + "'");
    } else {
        builder.AddNote(member, "non-abstract member declared here");
    }
}

void DiagnoseParameterName(DiagnosticEngine& diag, const FuncDecl& parent, const FuncDecl& child)
{
    // The caller should guarantee the pointers are non-null and valid!
    auto diagBuilder =
        diag.DiagnoseRefactor(DiagKindRefactor::sema_param_named_mismatched, child, MakeRange(child.identifier));
    auto& parentParams = parent.funcBody->paramLists[0]->params;
    auto& childParams = child.funcBody->paramLists[0]->params;
    CJC_ASSERT(parentParams.size() == childParams.size());
    for (size_t i = 0; i < parentParams.size(); ++i) {
        auto& parentParam = parentParams[i];
        auto& childParam = childParams[i];
        if (!parentParam->isNamedParam && childParam->isNamedParam) {
            diagBuilder.AddHint(MakeRange(childParam->GetIdentifierPos(), childParam->identifier),
                "this named parameter conflicts with the corresponding positional parameter in the supertype");
        } else if (parentParam->isNamedParam && !childParam->isNamedParam) {
            diagBuilder.AddHint(MakeRange(childParam->GetIdentifierPos(), childParam->identifier),
                "this positional parameter conflicts with the corresponding named parameter in the supertype");
        } else if (parentParam->isNamedParam && childParam->isNamedParam &&
            parentParam->identifier != childParam->identifier) {
            diagBuilder.AddHint(MakeRange(childParam->GetIdentifierPos(), childParam->identifier),
                "the corresponding parameter in the supertype is named '" + parentParam->identifier + "'");
        }
    }
    auto subDiag = SubDiagnostic(
        MakeRange(parent.GetIdentifierPos(), parent.identifier), "the corresponding function of the supertype is");
    diagBuilder.AddNote(subDiag);
}

std::string StringifyInconsistentTypes(const std::unordered_set<ModalTy>& inconsistentTypes, ModalTy childTy)
{
    std::set<ModalTy, CmpTyByNameModal> sortedTys(inconsistentTypes.cbegin(), inconsistentTypes.cend());
    sortedTys.erase(childTy);
    return "'" + Ty::GetModalTypesToStr(sortedTys, "', '") + "'";
}

// Caller guarantees the given 'index' has corresponding constraint node.
Ptr<Node> GetConstraintNodeByIndex(size_t index, Generic& generic)
{
    CJC_ASSERT(index < generic.typeParameters.size());
    CJC_NULLPTR_CHECK(generic.typeParameters[index]);
    auto gTy = generic.typeParameters[index]->GetTy();
    for (auto& constraint : generic.genericConstraints) {
        CJC_NULLPTR_CHECK(constraint->type);
        if (constraint->type->GetTy() == gTy) {
            return constraint.get();
        }
    }
    // Should not reach here.
    CJC_ABORT();
    return generic.typeParameters[index].get();
}

void DiagWeakVisibility(DiagnosticEngine& diag, const Decl& parent, const Decl& child, const Decl& diagNode)
{
    auto visibilityToString = [](const Decl& decl) -> std::string {
        if (decl.TestAttr(Attribute::PUBLIC)) {
            return "public";
        } else if (decl.TestAttr(Attribute::PROTECTED)) {
            return "protected";
        } else if (decl.TestAttr(Attribute::PRIVATE)) {
            return "private";
        } else {
            return "internal";
        }
    };
    auto parentRange = MakeRangeForDeclIdentifier(parent);
    auto childRange = MakeRangeForDeclIdentifier(child);
    std::string childHint =
        "the visibility of the deriving '" + child.identifier + "' is '" + visibilityToString(child) + "'";
    auto range = MakeRangeForDeclIdentifier(diagNode);
    auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_weak_visibility, range);
    if (diagNode.curMacroCall) {
        diag.AddMacroCallNote(builder.diagnostic, diagNode, range.begin);
    }
    if (&child == &diagNode) {
        builder.AddMainHintArguments(childHint);
    } else { // child is inherited from other parent
        builder.AddMainHintArguments("'" + child.identifier + "' is inherited");
        SubDiagnostic childNote(childRange, "the deriving '" + child.identifier + "' is defined here");
        childNote.AddMainHint(childRange, childHint);
        builder.AddNote(childNote);
    }
    SubDiagnostic parentNote(
        parentRange, "the visibility of the base '" + parent.identifier + "' is '" + visibilityToString(parent) + "'");
    if (parent.outerDecl->astKind == ASTKind::INTERFACE_DECL) {
        parentNote.AddMainHint(parentRange, "the base '" + parent.identifier + "' is in 'interface'");
    }
    builder.AddNote(parentNote);
}

// If node is from common part, check for decls extend or implement common decl.
bool NeedRecheck(InheritableDecl& id)
{
    auto superDecls = id.GetAllSuperDecls();
    std::vector<Ptr<ClassLikeDecl>> extendDecls;
    if (id.astKind == ASTKind::EXTEND_DECL) {
        auto ed = RawStaticCast<ExtendDecl*>(&id);
        if (auto decl = Ty::GetDeclPtrOfTy(ed->extendedType->GetTy()); decl && decl->IsNominalDecl()) {
            // extend in common part for specific decl.
            if (decl->TestAttr(Attribute::SPECIFIC)) {
                return true;
            }
            extendDecls = RawStaticCast<InheritableDecl*>(decl)->GetAllSuperDecls();
        }
    }
    auto checkCommon = [](Ptr<ClassLikeDecl> it) { return it->TestAttr(Attribute::COMMON); };
    return std::any_of(superDecls.cbegin(), superDecls.cend(), checkCommon) ||
        std::any_of(extendDecls.cbegin(), extendDecls.cend(), checkCommon);
}

void CheckImmutableStructExtension(DiagnosticEngine& diag, const ExtendDecl& ed)
{
    auto ty = ed.GetTy();
    if (!ty->IsStruct() || !ty->IsImmutableType()) {
        return;
    }
    for (const auto& member : ed.members) {
        if (!member->IsFunc() || !member->TestAttr(Attribute::MUT) || member->TestAttr(Attribute::INTERFACE_IMPL)) {
            continue;
        }
        if (auto modifier = FindModifier(*member, TokenKind::MUT)) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_mut_modifier_extend_of_struct, *modifier, ty.String());
        }
    }
}

// Check whether inheritance rules need to be checked.
bool NeedCheck(Node& node)
{
    if (!node.IsNominalDecl()) {
        return false;
    }
    // Only incremental compilation case will meet generic instantiated decl.
    // Decl from common part do not check again.
    if (node.TestAttr(Attribute::GENERIC_INSTANTIATED)) {
        return false;
    }
    // If node is from common part, check for decls extend or implement common decl.
    if (node.TestAttr(Attribute::FROM_COMMON_PART)) {
        // Except common decls.
        if (node.TestAttr(Attribute::COMMON)) {
            return false;
        }
        return NeedRecheck(*RawStaticCast<InheritableDecl*>(&node));
    }
    return true;
}

bool CompMemberSignatureByPosAndTy(Ptr<const MemberSignature> m1, Ptr<const MemberSignature> m2)
{
    if (m1->decl != m2->decl) {
        return CompNodeByPos(m1->decl, m2->decl);
    }
    return CompTyByNames(m1->ty, m2->ty);
}

} // namespace

namespace Cangjie {

bool AreChildBoundsLooser(const std::unordered_set<DataTy>& parentUppers,
    const std::unordered_set<DataTy>& childUppers, TypeManager& typeManager)
{
    if (childUppers.empty()) {
        // An unconstrained child accepts every type allowed by any parent bound.
        return true;
    }
    if (parentUppers.empty()) {
        // An unconstrained parent may pass any type, so a constrained child is stricter.
        return false;
    }
    // Every bound inherited from any parent must be a subtype of every child bound, otherwise the child
    // requires more than that parent guarantees (or is unrelated to an incomparable parent bound).
    for (auto childUpper : childUppers) {
        for (auto parentUpper : parentUppers) {
            if (!typeManager.IsSubtype(parentUpper, childUpper)) {
                return false;
            }
        }
    }
    return true;
}

std::vector<std::unordered_set<DataTy>> GetAllGenericUpperBounds(TypeManager& tyMgr, const Decl& decl)
{
    auto generic = decl.GetGeneric();
    if (!generic) {
        return {};
    }
    std::vector<std::unordered_set<DataTy>> allUpperBounds;
    for (auto& type : generic->typeParameters) {
        auto genericTy = DynamicCast<GenericsTy>(type->DataTy());
        if (!genericTy) {
            continue;
        }
        // NOTE: Since 'upperBounds' contains all direct and transitive non-generic upperbounds,
        //       we also need to collect generic upperBounds to check generic constraints correctly.
        std::set<DataTy> tys(genericTy->upperBounds.begin(), genericTy->upperBounds.end());
        std::queue<Ptr<GenericsTy>> q;
        q.push(genericTy);
        std::unordered_set<Ptr<GenericsTy>> traversedTy = {};
        while (!q.empty()) {
            auto gTy = q.front();
            q.pop();
            if (auto [_, success] = traversedTy.emplace(gTy); !success) {
                continue;
            }
            for (auto upper : gTy->upperBounds) {
                if (upper->IsGeneric()) {
                    q.push(RawStaticCast<GenericsTy*>(upper));
                    tys.emplace(upper);
                }
            }
        }
        if (tys.size() > 1) {
            allUpperBounds.emplace_back(std::unordered_set<DataTy>{tyMgr.GetIntersectionTy(tys)});
        } else {
            allUpperBounds.emplace_back(tys.begin(), tys.end());
        }
    }
    return allUpperBounds;
}

} // namespace Cangjie

void TypeChecker::TypeCheckerImpl::CheckInheritance(Package& pkg)
{
    StructInheritanceChecker checker(diag, typeManager, pkg, importManager, ci->invocation.globalOptions);
    checker.Check();
}

void StructInheritanceChecker::Check()
{
    if (pkg.TestAnyAttr(Attribute::IMPORTED, Attribute::TOOL_ADD)) {
        return;
    }
    std::vector<Ptr<const InheritableDecl>> structDecls;
    std::vector<Ptr<const ExtendDecl>> extendDecls;

    // Optimized: filter invalid declarations during collection to avoid second pass.
    Walker(&pkg, [&structDecls, &extendDecls, this](auto node) {
        if (!NeedCheck(*node)) {
            return VisitAction::WALK_CHILDREN;
        }
        // Optimized: early filter for broken or invalid type declarations during collection.
        if (node->TestAttr(Attribute::IS_BROKEN) || !node->GetTy().IsCorrect()) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (node->astKind == ASTKind::EXTEND_DECL) {
            auto extendDecl = RawStaticCast<ExtendDecl*>(node);
            // Optimized: check visibility during collection for extend decls.
            if (IsExtendVisibleInCurpkg(*extendDecl)) {
                extendDecls.emplace_back(extendDecl);
            }
        } else {
            structDecls.emplace_back(RawStaticCast<InheritableDecl*>(node));
        }
        return VisitAction::SKIP_CHILDREN;
    }).Walk();
    const auto localExtendCount = extendDecls.size();
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
    auto sortedExtends = GetAllNeedCheckExtended();
    // Optimized: filter and reserve space before inserting to avoid reallocation.
    if (!sortedExtends.empty()) {
        extendDecls.reserve(extendDecls.size() + sortedExtends.size());
        for (auto extendDecl : sortedExtends) {
            // Optimized: filter broken, invalid type, or invisible extends during insertion.
            if (!extendDecl->TestAttr(Attribute::IS_BROKEN) && extendDecl->GetTy().IsCorrect() &&
                IsExtendVisibleInCurpkg(*extendDecl)) {
                extendDecls.emplace_back(extendDecl);
            }
        }
    }
#endif

    Utils::ProfileRecorder::Start("Inheritance", "CheckMembers");
    // Optimized: all declarations are already filtered, so we can directly process them.
    for (auto decl : structDecls) {
        CheckMembersWithInheritedDecls(*decl);
    }
    for (auto decl : extendDecls) {
        CheckMembersWithInheritedDecls(*decl);
    }
    // Another extension may supply the interface, so wait until all implementations are marked.
    for (size_t i = 0; i < localExtendCount; ++i) {
        CheckImmutableStructExtension(diag, *extendDecls[i]);
    }
    Utils::ProfileRecorder::Stop("Inheritance", "CheckMembers");
    // Check generic upper bounds member confliction.
    Utils::ProfileRecorder::Start("Inheritance", "CheckAllUpperBoundsConfliction");
    CheckAllUpperBoundsConfliction();
    Utils::ProfileRecorder::Stop("Inheritance", "CheckAllUpperBoundsConfliction");
    // Check function confliction for instantiated decl.
    Utils::ProfileRecorder::Start("Inheritance", "CheckInstDupFuncsInNominalDecls");
    CheckInstDupFuncsInNominalDecls();
    Utils::ProfileRecorder::Stop("Inheritance", "CheckInstDupFuncsInNominalDecls");
    
    Native::FFI::Java::GenerateJavaForeignAbstractStub(this->structInheritedMembers);
    Native::FFI::ObjC::GenerateObjCForeignAbstractStub(this->structInheritedMembers);
}

/// Check declared members against visible and hidden inherited members. Report override and FFI errors and mark
/// invalid declarations as needed. Merge signatures and conflicts into visibleMembers only.
void StructInheritanceChecker::CheckAndMergeDeclaredMembers(
    const InheritableDecl& decl, MemberMap& visibleMembers, const MemberMap& invisibleMembers)
{
    for (auto& member : decl.GetMemberDecls()) {
        if (!member->GetTy().IsCorrect() || !member->outerDecl || member->TestAttr(Attribute::CONSTRUCTOR)) {
            continue;
        }
        MemberSignature signature{member, member->DataTy(), decl.DataTy(), GetThisParamModal(*member), nullptr,
            GetAllGenericUpperBounds(typeManager, *member)};
        auto checkInherited = [&](const MemberMap& members) {
            auto [begin, end] = members.equal_range(member->identifier);
            for (auto it = begin; it != end; ++it) {
                CheckInheritedMember(it->second, signature);
            }
        };
        checkInherited(visibleMembers);
        checkInherited(invisibleMembers);
        UpdateInheritedMemberIfNeeded(visibleMembers, signature);
    }
}

/// Recursively check decl and its bases, tracking active declarations in checkingDecls. Report inheritance errors,
/// mark implementations and cache inheritable members in structInheritedMembers. Skip cached declarations.
void StructInheritanceChecker::CheckMembersWithInheritedDecls(const InheritableDecl& decl)
{
    if (structInheritedMembers.count(&decl) > 0) {
        return;
    }
    checkingDecls.push_back(&decl);
    auto interfaceMembers = GetAndCheckInheritedInterfaces(decl);
    auto instanceMembers = GetAndCheckInheritedMembers(decl);
    auto [visibleMembers, invisibleMembers] = GetVisibleExtendMembersForExtend(decl);

    // Instance members take precedence over defaults from visible extensions.
    MergeInheritedMembers(visibleMembers, instanceMembers, decl.DataTy());
    for (const auto& entry : interfaceMembers) {
        CheckExtendExportDependence(decl, entry.second, visibleMembers);
    }
    CheckAndMergeDeclaredMembers(decl, visibleMembers, invisibleMembers);

    for (auto& entry : interfaceMembers) {
        auto& member = entry.second;
        member.isInheritedInterface = true;
        if (!member.conflictingProp) {
            CheckInheritedInterfaces(member, visibleMembers);
        }
    }
    MergeInheritedMembers(interfaceMembers, visibleMembers, decl.DataTy());
    // Keep conflicting properties through override matching, then avoid cascading unimplemented-member diagnostics.
    Utils::EraseIf(interfaceMembers, [](const auto& entry) { return entry.second.conflictingProp != nullptr; });
    for (const auto& entry : interfaceMembers) {
        DiagnoseForOverriddenMember(entry.second);
    }
    DiagnoseForUnimplementedInterfaces(interfaceMembers, decl);
    RemoveMembersShouldNotInherit(interfaceMembers);
    checkingDecls.pop_back();

    // Clear local merge state, but retain defaults hidden by stricter abstract signatures.
    for (auto& entry : interfaceMembers) {
        entry.second.isInheritedInterface = false;
        entry.second.extendDecl = nullptr;
    }
    structInheritedMembers.emplace(&decl, std::move(interfaceMembers));
}

/**
 * Return inherited interfaces' members's map with instantiated type declared in inheritance.
 * eg: class A <: I1<Int32> & I2 -> will return members with ty instantiated as I<Int32> I2.
 */
MemberMap StructInheritanceChecker::GetAndCheckInheritedInterfaces(const InheritableDecl& decl)
{
    std::set<ModalTy, CmpTyByNameModal> interfaceTys;
    for (auto& type : decl.inheritedTypes) {
        auto baseDecl = Ty::GetDeclPtrOfTy<InheritableDecl>(type->GetTy());
        if (!baseDecl || baseDecl->astKind != ASTKind::INTERFACE_DECL ||
            baseDecl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
            continue;
        }
        CheckMembersWithInheritedDecls(*baseDecl);
        interfaceTys.emplace(type->GetTy());
    }
    MemberMap members;
    // Merge inherited interfaces' members.
    for (auto iTy : interfaceTys) {
        auto interfaceDecl = Ty::GetDeclPtrOfTy<InheritableDecl>(iTy);
        if (auto it = structInheritedMembers.find(interfaceDecl); it != structInheritedMembers.end()) {
            MergeInheritedMembers(members, it->second, iTy.Ty(), true);
        }
    }
    DiagnoseForConflictInheritance(decl, members);
    return members;
}

/**
 * Get given decl's members' map with extended members of geiven decl.
 * eg: class A <: B -> will return members in B and in extend decls of B.
 *     extend A -> will return members in A.
 */
MemberMap StructInheritanceChecker::GetInheritedSuperMembers(
    const InheritableDecl& decl, ModalTy baseTy, const File& curFile, bool ignoreExtends)
{
    MemberMap members;
    // Merge inherited class members.
    if (auto it = structInheritedMembers.find(&decl); it != structInheritedMembers.end()) {
        MergeInheritedMembers(members, it->second, baseTy.Ty());
    }
    RemoveInvisibleMember(members, curFile.curPackage->fullPackageName);
    if (baseTy->IsClass()) {
        RemoveInapplicableAncestorMembers(typeManager, members, *baseTy);
    }
    if (ignoreExtends) {
        return members;
    }
    // Merge extend decls' members of given class.
    auto extends = typeManager.GetDeclExtends(decl);
    std::set<Ptr<ExtendDecl>, CmpNodeByPos> ordered(extends.begin(), extends.end());
    for (auto extend : ordered) {
        if (!extend->extendedType || !extend->extendedType->GetTy().IsCorrect()) {
            continue;
        }
        if (!importManager.IsExtendAccessible(curFile, *extend)) {
            continue;
        }
        if (IsInapplicableExtension(typeManager, *extend, *baseTy)) {
            continue;
        }
        CheckMembersWithInheritedDecls(*extend);
        auto extendIt = structInheritedMembers.find(extend);
        if (extendIt == structInheritedMembers.end()) {
            continue;
        }
        auto allVisibleMember = extendIt->second;
        RemoveInvisibleMember(allVisibleMember, curFile.curPackage->fullPackageName);
        // Cached signatures omit extension origins. Restore them locally for matching interface properties.
        bool applicable = typeManager.CheckExtendWithConstraint(*baseTy, extend);
        Utils::EraseIf(allVisibleMember, [applicable](const auto& entry) {
            return !applicable && Is<PropDecl>(entry.second.decl);
        });
        for (auto& entry : allVisibleMember) {
            if (Is<PropDecl>(entry.second.decl)) {
                entry.second.extendDecl = extend;
            }
        }
        MergeInheritedMembers(members, allVisibleMember, baseTy.Ty());
    }
    // Extension origins are only needed when comparing extensions of the same type.
    for (auto& entry : members) {
        entry.second.extendDecl = nullptr;
    }
    return members;
}

/**
 * Return inherited members' map with instantiated type declared in class inheritance.
 * Or inherited members of extended type of extend decl.
 * eg: class A <: B -> will return members in B and in extend decls of B.
 *     extend A -> will return members in A.
 */
MemberMap StructInheritanceChecker::GetAndCheckInheritedMembers(const InheritableDecl& decl)
{
    if (!decl.GetTy().IsCorrect()) {
        return {};
    }
    Ptr<InheritableDecl> baseDecl = nullptr;
    DataTy baseTy = nullptr;
    if (decl.astKind == ASTKind::CLASS_DECL) {
        auto& cd = static_cast<const ClassDecl&>(decl);
        baseDecl = cd.GetSuperClassDecl();
        baseTy = RawStaticCast<ClassTy*>(cd.DataTy())->GetSuperClassTy();
    } else if (decl.astKind == ASTKind::EXTEND_DECL) {
        auto& ed = static_cast<const ExtendDecl&>(decl);
        if (ed.extendedType) {
            baseDecl = Ty::GetDeclPtrOfTy<InheritableDecl>(ed.extendedType->DataTy());
            baseTy = ed.extendedType->DataTy();
        }
    }
    if (!baseDecl || !Ty::IsTyCorrect(baseTy) || baseDecl->TestAttr(Attribute::IN_REFERENCE_CYCLE)) {
        return {};
    }
    // If common decl is with specific implementation, using specific one.
    if (baseDecl->specificImplementation) {
        baseDecl = RawStaticCast<InheritableDecl*>(baseDecl->specificImplementation);
    }
    CheckMembersWithInheritedDecls(*baseDecl);
    if (decl.curFile) {
        return GetInheritedSuperMembers(*baseDecl, baseTy, *decl.curFile, decl.astKind == ASTKind::EXTEND_DECL);
    }
    return {};
}

/**
 * Spec: If the parent and child interfaces are implemented separately for extensions of the same type within the same
 * package, then the compiler will first check for extensions that implement the parent interface and then for
 * extensions that implement the child interface.
 *
 * So when checking extend declarations, only the parent interface extension of the current extension implementing
 * interface are collected.
 * If extended interface have no parent-child relationship, both extensions are collected.
 * If the interfaces of two extension implementations are cross-inherited, an error is reported.
 *
 * eg: interface I1 {}
 *     interface I2 <: I1 {}
 *     class A {}
 *     extend A <: I1 {}
 *     extend A <: I2 {}
 * when check 'extend A <: I1', member of 'extend A <: I2' will not be collected.
 * when check 'extend A <: I2', both will be collected.
 */
void StructInheritanceChecker::CollectExtendByInterfaceInherit(const std::set<Ptr<ExtendDecl>>& otherExtends,
    const ExtendDecl& curDecl, std::set<Ptr<ExtendDecl>, CmpNodeByPos>& ordered)
{
    auto extendedDecl = Ty::GetDeclPtrOfTy(curDecl.GetTy());
    if (auto rt = DynamicCast<RefType>(curDecl.extendedType.get()); rt && rt->GetTarget() && !extendedDecl) {
        // For Built-in generic type 'CPointer<T>'.
        extendedDecl = rt->GetTarget();
    }
    for (auto ed : std::as_const(otherExtends)) {
        if (ed == &curDecl) {
            continue;
        }
        // In the following scenarios, need to check whether to skip extension based on the inheritance relationship.
        // 1.both extensions are from the same package
        // 2.both extensions are from different packages, but both are visible in the same source file
        // If the two expansions are from different packages and ed is accessible in curDecl's package, need to collect.
        bool areAllFromOtherPkg = ed->fullPackageName != pkg.fullPackageName &&
            curDecl.fullPackageName != pkg.fullPackageName && IsExtendVisibleInCurpkg(*ed, &curDecl);
        if (ed->fullPackageName != curDecl.fullPackageName && !areAllFromOtherPkg) {
            if (importManager.IsExtendAccessible(*curDecl.curFile, *ed)) {
                ordered.emplace(ed);
            }
            continue;
        }
        std::optional<bool> skipExtend = DeterminingSkipExtendByInheritanceRelationship(curDecl, *ed, extendedDecl);
        // If 'skipExtend' is nullopt, the two extensions are not sequence-sensitive.
        if (!skipExtend.has_value() || !skipExtend.value()) {
            ordered.emplace(ed);
        }
    }
}

std::optional<bool> StructInheritanceChecker::DeterminingSkipExtendByInheritanceRelationship(
    const ExtendDecl& curDecl, ExtendDecl& ed, const Ptr<Decl>& extendedDecl)
{
    std::optional<bool> skipExtend = std::nullopt;
    std::pair<ModalTy, ModalTy> lastInherTy;
    auto mappingOfExtended2Ed =
        extendedDecl ? GenerateTypeMapping(*extendedDecl, ed.extendedType->GetTy()->TyArgs()) : TypeSubst();
    auto mappingOfExtended2CurExtend =
        extendedDecl ? GenerateTypeMapping(*extendedDecl, curDecl.extendedType->GetTy()->TyArgs()) : TypeSubst();
    for (auto& curDeclSuper : std::as_const(curDecl.inheritedTypes)) {
        DataTy hasSubImpl = nullptr;
        DataTy hasSuperImpl = nullptr;
        DataTy curDeclSuperInsTy = curDeclSuper->DataTy();
        auto typeArgs = extendedDecl ? extendedDecl->GetTy()->TyArgs() : std::vector<DataTy>();
        for (auto typeArg : typeArgs) {
            auto tyArgGen = StaticCast<GenericsTy*>(typeArg);
            auto mappingOfCurExtend2Extend =
                GenerateTypeMappingByTy(mappingOfExtended2CurExtend[tyArgGen], mappingOfExtended2Ed[tyArgGen]);
            curDeclSuperInsTy = typeManager.GetInstantiatedTy(curDeclSuperInsTy, mappingOfCurExtend2Extend);
        }
        Cangjie::MPTypeCheckerImpl::GetInheritedTypesWithSpecificImpl(
            ed.inheritedTypes, ed.specificImplementation != nullptr, !opts.commonPartCjos.empty());
        for (auto& edSuper : ed.inheritedTypes) {
            if (edSuper->DataTy() == curDeclSuperInsTy) {
                continue;
            }
            // Whether at least one extension's interface is the current sub-interface.
            if (typeManager.IsSubtype(edSuper->DataTy(), curDeclSuperInsTy)) {
                hasSubImpl = edSuper->DataTy();
            }
            // Whether at least one extension's interface is the current super-interface.
            if (typeManager.IsSubtype(curDeclSuperInsTy, edSuper->DataTy())) {
                hasSuperImpl = edSuper->DataTy();
            }
        }
        // Another extension implement sub-interface and super-interface of current extension interface at same
        // time, unable to decide which extension happens first.
        if (hasSubImpl && hasSuperImpl) {
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_check_sequence_cannot_decide, curDecl);
            std::string inherChainStr =
                hasSubImpl->String() + " <: " + curDeclSuperInsTy->String() + " <: " + hasSuperImpl->String();
            builder.AddNote(
                MakeRange(ed.identifier), "conflict with this extension, beacase of '" + inherChainStr + "'");
            return {};
        } else if (!hasSubImpl && !hasSuperImpl) {
            continue;
        }
        bool shouldDiag = skipExtend.has_value() && skipExtend.value() != (hasSubImpl != nullptr);
        if (shouldDiag) {
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_check_sequence_cannot_decide, curDecl);
            std::string lastInherStr = lastInherTy.first->String() + " <: " + lastInherTy.second->String();
            std::string curInherStr = hasSubImpl ? hasSubImpl->String() + " <: " + curDeclSuperInsTy->String()
                                                 : curDeclSuperInsTy->String() + " <: " + hasSuperImpl->String();
            builder.AddNote(MakeRange(ed.identifier),
                "conflict with this extension, beacase of '" + lastInherStr + "' and '" + curInherStr + "'");
            return {};
        }
        skipExtend = hasSubImpl != nullptr;
        lastInherTy = skipExtend.value() ? std::make_pair(hasSubImpl, curDeclSuperInsTy)
                                         : std::make_pair(curDeclSuperInsTy, hasSuperImpl);
    }
    return skipExtend;
}

void StructInheritanceChecker::CheckExtendExportDependence(
    const InheritableDecl& curDecl, const MemberSignature& interface, const MemberMap& implDecls)
{
    auto curExtend = DynamicCast<ExtendDecl>(&curDecl);
    if (!curExtend || !curDecl.IsExportedDecl()) {
        return;
    }
    auto identifier = interface.decl->identifier;
    auto foundMembers = implDecls.equal_range(identifier);
    for (auto it = foundMembers.first; it != foundMembers.second; ++it) {
        auto child = it->second;
        if (child.decl->astKind != interface.decl->astKind) {
            continue;
        }
        bool isImplFuncOrProp = interface.decl->astKind == ASTKind::PROP_DECL ||
            (interface.decl->IsFunc() && CheckFuncImplRelation(interface, child));
        auto parentOuter = interface.decl->outerDecl;
        auto childOuter = child.decl->outerDecl;
        CJC_NULLPTR_CHECK(childOuter);
        CJC_NULLPTR_CHECK(parentOuter);
        if (isImplFuncOrProp && parentOuter->IsExportedDecl() && !childOuter->IsExportedDecl()) {
            auto builder = diag.DiagnoseRefactor(
                DiagKindRefactor::sema_export_extend_depend_non_export_extend, curDecl, interface.decl->identifier);
            builder.AddNote(MakeRange(child.decl->outerDecl->begin, child.decl->outerDecl->end),
                "following extension cannot be exported");
        }
    }
}

std::pair<MemberMap, MemberMap> StructInheritanceChecker::GetVisibleExtendMembersForExtend(const InheritableDecl& decl)
{
    if (decl.astKind != ASTKind::EXTEND_DECL) {
        return {};
    }
    auto ed = RawStaticCast<const ExtendDecl*>(&decl);
    if (!ed->extendedType || !ed->extendedType->GetTy().IsCorrect()) {
        return {};
    }
    MemberMap interfaceMembers;
    MemberMap extendMembers;
    MemberMap invisibleInterfaceMembers;
    MemberMap invisibleExtendMembers;
    MultiTypeSubst mts;
    typeManager.GenerateGenericMapping(mts, *ed->extendedType->GetTy());
    auto extends = typeManager.GetAllExtendsByTy(*ed->extendedType->GetTy());
    std::set<Ptr<ExtendDecl>, CmpNodeByPos> ordered;
    CollectExtendByInterfaceInherit(extends, *ed, ordered);
    for (auto extend : ordered) {
        if (!extend->extendedType || !extend->extendedType->GetTy().IsCorrect() || extend == ed) {
            continue;
        }
        if (decl.fullPackageName != extend->fullPackageName && !extend->TestAttr(Attribute::PUBLIC)) {
            continue;
        }
        // Check if the 'extend' is visible from current decl. Store visible and invisble members in different maps.
        bool visibleExtend = typeManager.CheckGenericDeclInstantiation(extend, ed->extendedType->GetTy()->TyArgs());
        if (!visibleExtend) {
            // Invisible extend's MultiTypeSubst will not be generated by 'GenerateGenericMapping'. Generate here.
            typeManager.GenerateStructDeclGenericMapping(mts, *extend, *ed->extendedType->GetTy());
        }
        auto& interfaceMap = visibleExtend ? interfaceMembers : invisibleInterfaceMembers;
        auto& extendMap = visibleExtend ? extendMembers : invisibleExtendMembers;
        auto curInterfaceMap = GetAndCheckInheritedInterfaces(*extend);
        std::for_each(
            curInterfaceMap.begin(), curInterfaceMap.end(), [&extend](auto& m) { m.second.extendDecl = extend; });
        MergeInheritedMembers(interfaceMap, curInterfaceMap, ed->extendedType->DataTy());
        auto typeMapping = MultiTypeSubstToTypeSubst(mts);
        for (auto& edMember : extend->GetMemberDecls()) {
            if (!edMember->GetTy().IsCorrect() || !IsInheritedMemberVisible(*edMember, decl.fullPackageName)) {
                continue;
            }
            auto memberTy = typeManager.GetInstantiatedTy(edMember->DataTy(), typeMapping);
            auto structTy = typeManager.GetInstantiatedTy(extend->DataTy(), typeMapping);
            MemberSignature sig{edMember, memberTy, structTy, GetThisParamModal(*edMember), extend,
                GetAllGenericUpperBounds(typeManager, *edMember)};
            UpdateInheritedMemberIfNeeded(extendMap, sig);
        }
    }
    MergeInheritedMembers(interfaceMembers, extendMembers, ed->extendedType->DataTy());
    MergeInheritedMembers(invisibleInterfaceMembers, invisibleExtendMembers, ed->extendedType->DataTy());
    // Remove if member is abstract;
    auto isAbstract = [](auto it) { return it.second.decl->TestAttr(Attribute::ABSTRACT); };
    Utils::EraseIf(interfaceMembers, isAbstract);
    Utils::EraseIf(invisibleInterfaceMembers, isAbstract);
    return {interfaceMembers, invisibleInterfaceMembers};
}

void StructInheritanceChecker::CheckInheritedPropOverload(
    const MemberSignature& parent, const MemberSignature& child) const
{
    auto& pr = StaticCast<PropDecl>(*parent.decl);
    auto ch = DynamicCast<PropDecl>(child.decl);
    if (!ch) {
        return;
    }
    // prop overload with the same data type are accepted, so drop mode in comparison
    if (typeManager.IsTyEqual(parent.ty, child.ty) &&
        !pr.TestAttr(Attribute::STATIC) && !ch->TestAttr(Attribute::STATIC)) {
        return;
    }
    auto bd = diag.DiagnoseRefactor(DiagKindRefactor::sema_prop_redefinition, *ch, MakeRangeForDeclIdentifier(*ch));
    bd.AddNote(pr, MakeRangeForDeclIdentifier(pr), "'" + pr.identifier.Val() + "' is previously declared here");
}

// Check & report error with inherited members.
void StructInheritanceChecker::CheckInheritedMember(
    const MemberSignature& parent, const MemberSignature& child) const
{
    if (parent.decl->TestAttr(Attribute::ENUM_CONSTRUCTOR) && child.decl->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
        return; // Do not check between enum constructors.
    }
    if (parent.decl->outerDecl == child.decl->outerDecl) {
        return; // Do not check functions in same decl.
    }
    CheckSameNameInheritanceInfo(parent, *child.decl);
    if (child.decl->astKind != parent.decl->astKind) {
        return;
    }
    if (parent.decl->astKind == ASTKind::PROP_DECL) {
        if (CheckPropImplRelation(parent, child)) {
            CheckInheritanceAttributes(parent, *child.decl);
            CheckPropertyInheritance(parent, child);
        } else {
            CheckInheritedPropOverload(parent, child);
        }
    } else if (parent.decl->IsFunc()) {
        if (CheckFuncImplRelation(parent, child)) {
            CheckInheritanceAttributes(parent, *child.decl);
        }
    }
    CheckNativeFFI(parent, child);
}

void StructInheritanceChecker::DiagnosePropertyMutabilityConflict(const MemberSignature& member, const Node& node) const
{
    if (!member.conflictingProp) {
        return;
    }
    const auto decl = DynamicCast<Decl>(&node);
    auto range = decl ? MakeRange(decl->identifier) : MakeRange(node.begin, node.end);
    auto diagnostic = diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_prop_mut_conflict, node, range,
        member.decl->identifier.Val());
    for (auto prop : {StaticCast<PropDecl>(member.decl), member.conflictingProp.get()}) {
        diagnostic.AddNote(*prop, MakeRange(prop->identifier),
            prop->isVar ? "mutable property declared here" : "read-only property declared here");
    }
}

void StructInheritanceChecker::DiagnoseInheritedInsconsistType(const MemberSignature& member, const Node& node) const
{
    CJC_ASSERT(!member.inconsistentTypes.empty() && member.decl->IsFuncOrProp());
    std::string typeName = member.decl->astKind == ASTKind::PROP_DECL ? "type" : "return type";
    auto range = MakeRange(node.begin, node.end);
    if (auto decl = DynamicCast<const Decl*>(&node)) {
        range = MakeRange(decl->identifier);
    }
    auto diagBuilder = diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_member_type_inconsistent, node, range,
        typeName, DeclKindToString(*member.decl), member.decl->identifier.Val());
    std::string message = StringifyInconsistentTypes(member.inconsistentTypes, {TypeManager::GetInvalidTy()});
    diagBuilder.AddNote("conflict types are " + message);
}

void StructInheritanceChecker::DiagnoseForConflictInheritance(
    const InheritableDecl& decl, const MemberMap& members) const
{
    std::set<std::string> names;
    for (auto& it : std::as_const(members)) {
        names.emplace(it.first);
    }

    for (auto it = names.begin(); it != names.end();) {
        std::string identifier = *it;
        auto found = members.equal_range(identifier);
        auto count = static_cast<size_t>(std::distance(found.first, found.second));
        // Only function and prop allow overloading.
        bool allFunc = std::all_of(found.first, found.second, [](auto& it) { return it.second.decl->IsFunc(); }) ||
            std::all_of(found.first, found.second, [](auto it) {
                return it.second.decl->astKind == ASTKind::PROP_DECL;
            });
        if (count > 1 && !allFunc) {
            auto diagBuilder = diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_super_member_kind_inconsistent,
                decl, MakeRange(decl.identifier), identifier);
            OrderedDeclSet sorted;
            for (auto mIt = found.first; mIt != found.second; ++mIt) {
                sorted.emplace(mIt->second.decl);
            }
            for (auto member : sorted) {
                auto message = DeclKindToString(*member) + " member";
                diagBuilder.AddNote(*member, MakeRange(member->identifier), message);
            }
            // If astKind already conflicted, do not report further inherited types inconsistent error.
            it = names.erase(it);
        } else {
            ++it;
        }
    }
    // Report error when inherited property members types are inconsistent.
    for (const auto& identifier : std::as_const(names)) {
        auto found = members.equal_range(identifier);
        for (auto it = found.first; it != found.second; ++it) {
            const auto& member = it->second;
            DiagnosePropertyMutabilityConflict(member, decl);
            if (!member.inconsistentTypes.empty() && member.decl->astKind == ASTKind::PROP_DECL) {
                // when all conflict types of prop have the same data type, no error need report.
                std::set<DataTy> conflictTypes{};
                for (auto propTy : member.inconsistentTypes) {
                    conflictTypes.insert(propTy.Ty());
                }
                if (conflictTypes.size() == 1) {
                    continue;
                }
                DiagnoseInheritedInsconsistType(member, decl);
            }
        }
    }
}

#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
/**
 * Check whether the member in the parent class extension can completely overwrite the member in the interface.
 * eg:
 * interface I1 {
 *     func test(): Unit {}
 * }
 * interface I2 {}
 * class A<T> {}
 * extend<T> A<T> where T <: I2 {
 *     public func test(): Unit {}
 * }
 * class B<T> <: A<T> & I1 {}
 *
 * The generic constraint of `extend A` is inconsistent with `class B <: A`, function `test` cannot override or
 * implement it in interface `I1`.
 */
void StructInheritanceChecker::CheckIncompleteOverrideOrImplOfExtend(
    const MemberSignature& interface, const MemberSignature& child) const
{
    auto childOuter = child.decl->outerDecl;
    if (!childOuter || childOuter->astKind != ASTKind::EXTEND_DECL) {
        return;
    }
    auto childOuterEd = StaticCast<ExtendDecl*>(childOuter);
    auto childOuterDecl = GetRealTarget(childOuterEd->extendedType->GetTarget());
    if (!childOuterDecl) {
        return;
    }
    auto isChildInCheckingDecl = [this, &childOuterDecl]() {
        if (checkingDecls.empty()) {
            return false;
        }
        if (checkingDecls[0] == childOuterDecl) {
            return true;
        }
        auto allChildExtends = typeManager.GetAllExtendsByTy(*childOuterDecl->GetTy());
        for (auto extend : allChildExtends) {
            if (extend == checkingDecls[0]) {
                return true;
            }
        }
        return false;
    };
    if (!childOuterDecl->GetTy()->HasGeneric() || isChildInCheckingDecl()) {
        return;
    }
    auto curClassTy = DynamicCast<ClassTy>(checkingDecls[0]->DataTy());
    if (!curClassTy || childOuterDecl->astKind != ASTKind::CLASS_DECL) {
        return;
    }
    MultiTypeSubst m;
    typeManager.GenerateGenericMapping(m, *curClassTy);
    auto instSupers = typeManager.GetInstantiatedTys(childOuterDecl->GetTy(), m);
    auto diagForIncompleteOverrideOrImplement = [this, &interface, &child, &childOuterDecl]() {
        std::string funcOrProp = child.decl->astKind == ASTKind::FUNC_DECL ? "function" : "prop";
        std::string memberStr = funcOrProp + " '" + child.decl->identifier.Val() + "' in '" +
            childOuterDecl->identifier.Val() + "''s extension";
        std::string interfaceBeOverrided = "interface '" + interface.decl->outerDecl->identifier + "'";
        if (interface.decl->TestAttr(Attribute::DEFAULT)) {
            auto builder = diag.DiagnoseRefactor(
                DiagKindRefactor::sema_cannot_override, *checkingDecls[0], funcOrProp, child.decl->identifier);
            builder.AddNote(MakeRange(child.decl->identifier),
                "member " + memberStr + " conflict with that in " + interfaceBeOverrided);
        } else {
            std::string prefix = checkingDecls[0]->astKind == ASTKind::EXTEND_DECL ? "extend " : "";
            std::string classNameOverride = prefix +
                (checkingDecls[0]->GetTy()->IsNominal() ? checkingDecls[0]->GetTy()->name
                                                        : checkingDecls[0]->GetTy().String());
            auto builder =
                diag.Diagnose(*checkingDecls[0], DiagKind::sema_interface_member_must_be_implemented_in_struct,
                    funcOrProp, ToSignatureString(*child.decl, child.ty, child.thisMode),
                    classNameOverride);
            builder.AddNote(MakeRange(child.decl->identifier),
                "member " + memberStr + " may not be visible to '" + classNameOverride + "'");
        }
    };
    for (auto inst : instSupers) {
        if (!typeManager.CheckGenericDeclInstantiation(childOuterEd, inst->TyArgs())) {
            diagForIncompleteOverrideOrImplement();
            return;
        }
    }
}
#endif

void StructInheritanceChecker::DiagnoseSuperPropertyConflict(const MemberSignature& member)
{
    DiagnosePropertyMutabilityConflict(member, *checkingDecls.back());
    auto decl = DynamicCast<const ClassDecl*>(checkingDecls.back());
    if (!decl) {
        return;
    }
    for (const auto& base : decl->inheritedTypes) {
        if (base && base->GetTy().IsCorrect() && base->GetTy()->IsClass()) {
            reportedSuperPropConflicts.emplace(base.get(), member.decl->identifier.Val());
            return;
        }
    }
}

void StructInheritanceChecker::CheckInheritedInterfaces(
    const MemberSignature& interface, const MemberMap& implDecls)
{
    auto identifier = interface.decl->identifier;
    auto foundMembers = implDecls.equal_range(identifier);
    for (auto it = foundMembers.first; it != foundMembers.second; ++it) {
        auto child = it->second;
        CheckSameNameInheritanceInfo(interface, *child.decl);
        if (child.decl->astKind != interface.decl->astKind) {
            continue;
        }
        if (interface.decl->astKind == ASTKind::PROP_DECL) {
            if (!CheckPropImplRelation(interface, child)) {
                CheckInheritedPropOverload(interface, child);
            } else if (child.conflictingProp) {
                DiagnoseSuperPropertyConflict(child);
            } else {
                CheckInheritanceForInterface(interface, child);
                CheckPropertyInheritance(interface, child);
            }
        } else if (interface.decl->IsFunc()) {
            if (CheckFuncImplRelation(interface, child)) {
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
                CheckIncompleteOverrideOrImplOfExtend(interface, child);
#endif
                CheckInheritanceForInterface(interface, child);
                CheckMutModifierCompatible(interface, *child.decl);
            }
        }
        CheckNativeFFI(interface, child);
    }
    if (interface.decl->TestAttr(Attribute::DEFAULT)) {
        interface.decl->EnableAttr(Attribute::INTERFACE_IMPL);
    }
}

/**
 * Diagnoses unimplemented interface members and abstract methods in structs/classes.
 *
 * This method identifies members that should be implemented but are not, according to inheritance rules.
 *
 * CHECK EXCLUSIONS (skips checking for):
 * 1. Broken declarations (marked with IS_BROKEN or HAS_BROKEN)
 * 2. Foreign structs (marked with FOREIGN attribute)
 * 3. Mirror structs (marked with OBJ_C_MIRROR attribute)
 * 4. Wrapper classes generated for Java/ObjC interop, whose members are
 *    generated after typecheck
 *
 * MEMBER EXCLUSIONS (members that are skipped):
 * 1. Non-inheritable members (non-properties, non-functions)
 * 2. Members defined in extend declarations
 * 3. Built-in operator functions in extend declarations
 * 4. Common interface members with no body (IsCommonWithoutDefault)
 * 5. Members defined in foreign types (member.decl->outerDecl has FOREIGN attribute)
 * 6. Abstract members from abstract classes in extend declarations
 * 7. Abstract members from interfaces inherited by extend declarations
 *
 * UNIMPLEMENTED MEMBER DETECTION RULES:
 * - An abstract member is unimplemented if:
 *   * The member has ABSTRACT attribute
 *   * The containing type is NOT abstract AND NOT an interface
 *   * The member's outerDecl is the struct being checked
 *
 * @param members Map of all members in the struct
 * @param structDecl The struct/class/interface/extend being checked
 */
void StructInheritanceChecker::DiagnoseForUnimplementedInterfaces(const MemberMap& members, const Decl& structDecl)
{
    // Do not check unimplemented function for:
    // 1. Broken declarations (IS_BROKEN/HAS_BROKEN): their own diagnostic is the only actionable one,
    //    and their members may be intentionally left for a later lowering step.
    // 2. Foreign struct.
    // 3. Mirror struct.
    // 4. Wrapper classes generated for java interop (corresponding members are generated after typecheck).
    // 5. Handle wrapper classes generated for objc interop (corresponding members are generated after
    // typecheck).
    if (structDecl.TestAnyAttr(Attribute::IS_BROKEN, Attribute::HAS_BROKEN) ||
        IsExternalForeign(structDecl) ||
        structDecl.TestAnyAttr(Attribute::OBJ_C_FOREIGN, Attribute::OBJ_C_FOREIGN_INTERFACE_HANDLE_WRAPPER) ||
        structDecl.TestAttr(Attribute::JAVA_FOREIGN_SYNTHETIC_WRAPPER)) {
        return;
    }
    std::string prefix = structDecl.astKind == ASTKind::EXTEND_DECL ? "extend " : "";
    std::string structName =
        prefix + (structDecl.GetTy()->IsNominal() ? structDecl.GetTy()->name : structDecl.GetTy()->String());
    std::multimap<Ptr<Decl>, const MemberSignature*> unImplementedDecl;
    std::vector<Ptr<const MemberSignature>> unImplementedMembers;
    for (auto& [identifier, member] : members) {
        bool notInheritable = member.decl->astKind != ASTKind::PROP_DECL && !member.decl->IsFunc();
        bool ignored = notInheritable || member.extendDecl || opts.compileCjd;
        if (ignored) {
            continue; // Do not report error for not inheritable member or member in other extends.
        }
        if (IsBuiltInOperatorFuncInExtend(member, structDecl)) {
            continue;
        }
        // common inherit decl may not impletement all interface members.
        if (structDecl.TestAttr(Attribute::COMMON) && member.isInheritedInterface) {
            // impletement but no body
            if (IsCommonWithoutDefault(*member.decl) && member.decl->outerDecl == &structDecl) {
                continue;
            }
        }
        // Unimplemented decls can be ignored if:
        // 1. decl is defined in foreign struct;
        // 2. abstract decl in abstract class && current is extend decl.
        // 3. abstract decl in interface inherited by extended type decl.
        bool inForeignType = IsExternalForeign(*member.decl->outerDecl);
        bool extendInheritedAbstract = member.decl->outerDecl->TestAttr(Attribute::ABSTRACT) &&
            member.decl->TestAttr(Attribute::ABSTRACT) && structDecl.astKind == ASTKind::EXTEND_DECL;
        bool extendAbsInheritedInterface = structDecl.astKind == ASTKind::EXTEND_DECL &&
            member.decl->TestAttr(Attribute::ABSTRACT) && !member.isInheritedInterface;
        if (inForeignType || extendInheritedAbstract || extendAbsInheritedInterface) {
            continue;
        }
        std::string type = DeclKindToString(*member.decl);
        bool isAbstractClass = structDecl.TestAttr(Attribute::ABSTRACT) && structDecl.astKind == ASTKind::CLASS_DECL;
        bool isAbstractDecl = isAbstractClass || structDecl.astKind == ASTKind::INTERFACE_DECL;
        bool isStaticAbsMember = member.decl->TestAttr(Attribute::STATIC, Attribute::ABSTRACT);
        if (member.decl->TestAttr(Attribute::ABSTRACT) && !isAbstractDecl) {
            unImplementedDecl.emplace(member.decl, &member);
            unImplementedMembers.emplace_back(&member);
        } else if (member.shouldBeImplemented) {
            diag.Diagnose(structDecl, DiagKind::sema_interface_member_must_be_implemented, type,
                ToSignatureString(*member.decl, member.ty, member.thisMode), structName);
        } else if (member.decl->outerDecl != &structDecl) {
            if (isStaticAbsMember && isAbstractClass) {
                auto structNameRange = MakeRange(structDecl.identifier);
                (void)diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_abstract_class_static_unimplement_func,
                    structDecl, structNameRange, structName, type, identifier);
            } else if (!member.inconsistentTypes.empty()) {
                // When inherit functions from interfaces which has inconsistent types, we need report error here.
                DiagnoseInheritedInsconsistType(member, structDecl);
            }
        }
    }
    if (!unImplementedMembers.empty()) {
        DiagKindRefactor kind;
        if (structDecl.IsClassLikeDecl()) {
            kind = DiagKindRefactor::sema_class_need_abstract_modifier_or_func_need_impl;
        } else {
            kind = DiagKindRefactor::sema_need_member_implementation;
        }
        DiagnosticBuilder builder = diag.DiagnoseRefactor(kind, structDecl, structName);
        std::stable_sort(unImplementedMembers.begin(), unImplementedMembers.end(), CompMemberSignatureByPosAndTy);
        for (auto member : unImplementedMembers) {
            std::string identifierName;
            if (unImplementedDecl.count(member->decl) > 1) {
                identifierName = "'" + member->decl->identifier.Val() + "', of type: " + member->ty->String();
            } else {
                identifierName = "'" + member->decl->identifier.Val() + "'";
            }
            std::string abstractType =
                member->decl->outerDecl->astKind == ASTKind::CLASS_DECL ? "abstract" : "interface";
            std::string note =
                "unimplemented " + abstractType + " " + DeclKindToString(*member->decl) + " " + identifierName;
            builder.AddNote(*member->decl, note);
        }
    }
}

/**
 * Check if child overrides the extended parent with default implementation in interface extension.
 */
bool StructInheritanceChecker::IsExtendedDefaultImpl(const MemberSignature& parent, const Decl& child) const
{
    if (Utils::NotIn(parent.decl->astKind, {ASTKind::FUNC_DECL, ASTKind::PROP_DECL}) ||
        !HasDefaultImpl(*parent.decl) || parent.decl->outerDecl->astKind != ASTKind::INTERFACE_DECL ||
        child.outerDecl->astKind == ASTKind::EXTEND_DECL) {
        return false;
    }
    if (TypeManager::HasThisParam(child) && TypeManager::HasThisParam(*parent.decl) &&
        TypeManager::GetThisParamMode(child) != TypeManager::GetThisParamMode(*parent.decl)) {
        return false;
    }
    return typeManager.HasExtensionRelation(*child.outerDecl->GetTy(), *parent.decl->outerDecl->GetTy());
}

/**
 * Check if:
 * 1. member in extend is not shadow parent members,
 * 2. member in class is not shadow extend members of parent decl.
 * return true if not shadow, return false if shadowed.
 */
bool StructInheritanceChecker::CheckExtendMemberValid(const MemberSignature& parent, const Decl& child) const
{
    auto childRange = child.identifier.Empty() ? MakeRange(child.begin, child.end) : MakeRange(child.identifier);
    if (parent.extendDecl) {
        // When parent is default implement and has been copyed by other extend, or parent is defined in other extend,
        // it should be check shadow between parent and child which is in extend too.
        if (!parent.decl->TestAnyAttr(Attribute::DEFAULT, Attribute::IN_EXTEND) &&
            child.TestAttr(Attribute::IN_EXTEND)) {
            return true;
        }
        auto structTy = child.outerDecl->GetTy();
        std::string typeName = "extend " + (structTy->IsNominal() ? structTy->name : structTy->String());
        diag.DiagnoseRefactor(
            DiagKindRefactor::sema_extend_member_cannot_shadow, child, childRange, child.identifier, typeName);
    } else if (auto isExtended = IsExtendedDefaultImpl(parent, child);
        isExtended || parent.decl->outerDecl->astKind == ASTKind::EXTEND_DECL) {
        std::string type = DeclKindToString(*parent.decl);
        auto diagnose = diag.DiagnoseRefactor(
            DiagKindRefactor::sema_extend_function_cannot_overridden, child, childRange, type, child.identifier);
        if (!isExtended) {
            auto parentRange = parent.decl->identifier.Empty() ? MakeRange(parent.decl->begin, parent.decl->end)
                                                               : MakeRange(parent.decl->identifier);
            diagnose.AddNote(*parent.decl, parentRange, "overridden definition of '" + child.identifier + "' is here");
        }
    } else if (child.outerDecl->astKind == ASTKind::EXTEND_DECL) {
        auto parentRange = parent.decl->identifier.Empty() ? MakeRange(parent.decl->begin, parent.decl->end)
                                                           : MakeRange(parent.decl->identifier);
        auto ed = RawStaticCast<ExtendDecl*>(child.outerDecl);
        auto diagnose = diag.DiagnoseRefactor(DiagKindRefactor::sema_extend_member_cannot_shadow, child, childRange,
            child.identifier, ed->GetTy().String());
        diagnose.AddNote(*parent.decl, parentRange, "shadowed definition of '" + child.identifier + "' is here");
    } else {
        return true;
    }
    return false;
}

/**
 * @p parent and @p child are considered as inherited members in structure declaration not interfaces' members.
 * Report errors when:
 * 1. parent and child have different 'static' status.
 * 2. child conflict with parent when two have different node kind.
 * 3. child shadows parent when two have same node kind, but parent is not opened.
 */
void StructInheritanceChecker::CheckSameNameInheritanceInfo(const MemberSignature& parent, const Decl& child) const
{
    std::string name = child.identifier;
    auto parentDecl = parent.decl;
    std::string childStatic = child.TestAttr(Attribute::STATIC) ? "static" : "non-static";
    std::string parentStatic = parentDecl->TestAttr(Attribute::STATIC) ? "static" : "non-static";
    std::string inheritance =
        checkingDecls[0]->astKind == ASTKind::EXTEND_DECL ? "extended type" : "parent class or interfaces";
    if (child.TestAttr(Attribute::STATIC) != parentDecl->TestAttr(Attribute::STATIC)) {
        diag.Diagnose(child, DiagKind::sema_static_and_non_static_member_cannot_have_same_name, childStatic, name,
            parentStatic, inheritance);
        return;
    }
    if (child.astKind != parentDecl->astKind) {
        if (parent.extendDecl || parent.isInheritedInterface || CheckExtendMemberValid(parent, child)) {
            auto build = diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_member_kind_inconsistent, child,
                MakeRange(child.identifier), DeclKindToString(child), name, DeclKindToString(*parentDecl), inheritance);
            build.AddNote(*parentDecl, MakeRange(parentDecl->identifier), "found conflict here");
        }
    } else if (parentDecl->astKind == ASTKind::VAR_DECL) {
        diag.Diagnose(child, DiagKind::sema_member_variable_can_not_shadow, name);
    }
}

void StructInheritanceChecker::CheckInheritanceAttributes(const MemberSignature& parent, const Decl& child) const
{
    auto parentDecl = parent.decl;
    if (child.astKind != parentDecl->astKind || (parentDecl->astKind != ASTKind::PROP_DECL && !parentDecl->IsFunc())) {
        return;
    }
    std::string type = DeclKindToString(*parentDecl);
    std::string name = child.identifier;
    if (!CheckExtendMemberValid(parent, child) || checkingDecls[0]->astKind == ASTKind::EXTEND_DECL) {
        return;
    }
    if (!parentDecl->TestAttr(Attribute::STATIC) && child.TestAttr(Attribute::REDEF)) {
        diag.Diagnose(child, DiagKind::sema_func_no_override_or_redefine_modifier, "redef", type, name);
    } else if (!parentDecl->TestAttr(Attribute::ABSTRACT) && !parentDecl->TestAttr(Attribute::STATIC)) {
        bool notInInterface = parentDecl->outerDecl->astKind != ASTKind::INTERFACE_DECL;
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
        if ((!parentDecl->TestAttr(Attribute::OPEN) && notInInterface) || TestManager::IsDeclOpenToMock(*parentDecl)) {
            DiagCannotOverride(diag, child, *parentDecl);
#endif
        } else if (child.TestAttr(Attribute::ABSTRACT) && notInInterface) {
            diag.Diagnose(child, DiagKind::sema_invalid_override_member_in_class, type, child.identifier.Val(), type);
        } else if (child.TestAttr(Attribute::ABSTRACT) && !notInInterface) {
            // An abstract redeclaration of an interface default-implemented member is illegal; the
            // default implementation must be kept (or overridden with a concrete body). This is usually
            // caught by CheckInheritanceForInterface, but when the default implementation is reached
            // through an intermediate abstract superclass (e.g. C <: B <: I, B does not redeclare it),
            // CheckInheritanceForInterface receives the inherited interface member as the child rather
            // than the abstract redeclaration, so the error is missed and compilation proceeds to VTable
            // generation where it crashes. Report it here instead.
            DiagnoseAbstractInterfaceOverride(diag, *parentDecl, child);
        }
    }
}

void StructInheritanceChecker::CheckInheritanceForInterface(
    const MemberSignature& interface, const MemberSignature& child) const
{
    auto interfaceMember = interface.decl;
    auto childDecl = child.decl;
    if (childDecl->astKind != interfaceMember->astKind ||
        (interfaceMember->astKind != ASTKind::PROP_DECL && !interfaceMember->IsFunc())) {
        return;
    }
    if (childDecl->TestAttr(Attribute::ABSTRACT) && !interfaceMember->TestAttr(Attribute::ABSTRACT)) {
        DiagnoseAbstractInterfaceOverride(diag, *interfaceMember, *childDecl);
    }
    // Mark child member implment abstract function of inherted interface. Used to determine whether child needs to
    // be exported.
    childDecl->EnableAttr(Attribute::INTERFACE_IMPL);
    auto setInterfaceImplAttr = [](const OwnedPtr<FuncDecl>& fd) { fd->EnableAttr(Attribute::INTERFACE_IMPL); };
    if (auto pd = DynamicCast<PropDecl>(childDecl)) {
        std::for_each(pd->getters.begin(), pd->getters.end(), setInterfaceImplAttr);
        std::for_each(pd->setters.begin(), pd->setters.end(), setInterfaceImplAttr);
    }
}

/**
 * Report error when no inherited which has same identifier existing for current member.
 */
void StructInheritanceChecker::DiagnoseForOverriddenMember(const MemberSignature& child) const
{
    if (child.replaceOther) {
        return;
    }
    auto childDecl = child.decl;
    std::string type = DeclKindToString(*childDecl);
    if (childDecl->TestAttr(Attribute::OVERRIDE)) {
        diag.Diagnose(*childDecl, DiagKind::sema_missing_overridden_func, type, childDecl->identifier.Val(), type);
    } else if (childDecl->TestAttr(Attribute::REDEF) && childDecl->TestAttr(Attribute::STATIC)) {
        diag.Diagnose(*childDecl, DiagKind::sema_missing_redefined_func, type, childDecl->identifier.Val(), type);
    }
}

void StructInheritanceChecker::CheckAccessVisibility(const Decl& parent, const Decl& child, const Decl& diagNode) const
{
    CJC_NULLPTR_CHECK(parent.outerDecl);
    // Do not report error if the `parent` cannot be implemented.
    bool canBeImplemented = parent.TestAnyAttr(Attribute::ABSTRACT, Attribute::OPEN, Attribute::STATIC) ||
        parent.outerDecl->astKind == ASTKind::INTERFACE_DECL;
    if (!canBeImplemented) {
        return;
    }
    // |--------------|--------|-----------|---------|---------|
    // | parent\child | public | protected | default | private |
    // |--------------|--------|-----------|---------|---------|
    // | public       | ok     | case 1    | case 1  | case 1  |
    // | protected    | ok     | ok        | case 2  | case 2  |
    // | default      | ok     | ok        | ok      | case 3  |
    // | private      | ok     | ok        | ok      | ok      |
    // |--------------|--------|-----------|---------|---------|
    bool weakVisibility =
        // case 1
        (parent.TestAttr(Attribute::PUBLIC) && !child.TestAttr(Attribute::PUBLIC)) ||
        // case 2
        (parent.TestAttr(Attribute::PROTECTED) && !child.TestAnyAttr(Attribute::PUBLIC, Attribute::PROTECTED)) ||
        // case 3
        (!parent.TestAnyAttr(Attribute::PUBLIC, Attribute::PROTECTED, Attribute::PRIVATE) &&
            child.TestAttr(Attribute::PRIVATE));
    if (weakVisibility) {
        DiagWeakVisibility(diag, parent, child, diagNode);
    }
}

namespace Cangjie {
void CheckGenericTypeBoundsMapped(const Decl& parent, const Decl& child,
    std::vector<std::unordered_set<DataTy>> parentBounds, std::vector<std::unordered_set<DataTy>> childBounds,
    DiagnosticEngine& diag, TypeManager& typeManager)
{
    if (parent.GetGenericsCount() != child.GetGenericsCount()) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_generic_member_type_argument_different,
            child, MakeRange(child.identifier), DeclKindToString(child), child.identifier.GetRawText(),
            std::to_string(child.GetGenericsCount()), "its inherited declaration",
            std::to_string(parent.GetGenericsCount()))
            .AddNote(parent, MakeRange(parent.identifier), "inherited declaration is here");
        return;
    }
    auto childGeneric = child.GetGeneric();
    TypeSubst typeMapping = typeManager.GenerateGenericMappingFromGeneric(parent, child);

    if (!childGeneric) {
        return;
    }

    CJC_ASSERT(parentBounds.size() == childBounds.size());
    // Child's constraint should be looser or same with the parent's constraint;
    for (size_t i = 0; i < parentBounds.size(); ++i) {
        auto childUppers = childBounds[i];
        (void)childUppers.erase(typeManager.GetAnyTy()); // Remove upper bound of type 'Any'.
        if (childUppers.empty()) {
            continue; // Empty upperBounds is always looser.
        }
        auto& parentUppers = parentBounds[i];
        std::unordered_set<DataTy> instUppers;
        for (auto it : parentUppers) {
            instUppers.emplace(typeManager.GetInstantiatedTy(it, typeMapping));
        }
        if (!AreChildBoundsLooser(instUppers, childUppers, typeManager)) {
            auto parentConstraints =
                instUppers.empty() ? std::string("empty") : "'" + Ty::GetTypesToStableStr(instUppers, "', '") + "'";
            auto gc = GetConstraintNodeByIndex(i, *childGeneric);
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_generic_constraint_not_looser, *gc);
            builder.AddNote("parent constraint is " + parentConstraints);
        }
    }
}
} // namespace Cangjie

void StructInheritanceChecker::CheckGenericTypeArgInfo(const Decl& parent, const Decl& child)
{
    auto parentGeneric = parent.GetGeneric();
    auto childGeneric = child.GetGeneric();

    if (parentGeneric->typeParameters.size() != childGeneric->typeParameters.size()) {
        diag.DiagnoseRefactor(DiagKindRefactor::sema_generic_member_type_argument_different,
            child, MakeRange(child.identifier), DeclKindToString(child), child.identifier.GetRawText(),
            std::to_string(child.GetGenericsCount()), "its inherited declaration",
            std::to_string(parent.GetGenericsCount()))
            .AddNote(parent, MakeRange(parent.identifier), "inherited declaration is here");
        return;
    }

    auto parentBounds = GetAllGenericUpperBounds(typeManager, parent);
    auto childBounds = GetAllGenericUpperBounds(typeManager, child);

    Cangjie::CheckGenericTypeBoundsMapped(parent, child, parentBounds, childBounds, diag, typeManager);
}

void StructInheritanceChecker::CheckGenericTypeArgInfo(
    const MemberSignature& parent, const MemberSignature& child) const
{
    auto parentGeneric = parent.decl->GetGeneric();
    auto childGeneric = child.decl->GetGeneric();
    bool diffStatus = parent.decl->TestAttr(Attribute::STATIC) != child.decl->TestAttr(Attribute::STATIC);
    if (!parentGeneric || !childGeneric || diffStatus) {
        return;
    }

    Cangjie::CheckGenericTypeBoundsMapped(
        *parent.decl, *child.decl, parent.upperBounds, child.upperBounds, diag, typeManager);
}

void StructInheritanceChecker::CheckPropertyInheritance(
    const MemberSignature& parent, const MemberSignature& child) const
{
    auto parentDecl = parent.decl;
    // Caller guarantees parent and child have same astKind.
    if (parentDecl->astKind != ASTKind::PROP_DECL) {
        return;
    }
    auto parentProp = StaticCast<PropDecl>(parentDecl);
    auto childProp = StaticCast<PropDecl>(child.decl);
    bool sameMode = parentProp->TyMode() == childProp->TyMode();
    if (childProp->TestAttr(Attribute::STATIC) && typeManager.IsCopyType(childProp->DataTy())) {
        sameMode = true;
    }
    // do not consider copy type here, because mode of prop is also mode of this param, different mode in prop type
    // means different this mode, and override prop must have the same this mode.
    if (!typeManager.IsTyEqual(parent.ty, child.ty) || !sameMode || !parent.inconsistentTypes.empty()) {
        diag.Diagnose(*child.decl, DiagKind::sema_property_override_implement_type_diff);
    }
    if (childProp->isVar != parentProp->isVar) {
        if (parentProp->isVar) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_property_have_same_declaration_in_inherit_mut, *childProp,
                childProp->identifier.Val());
        } else {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_property_have_same_declaration_in_inherit_immut, *childProp,
                childProp->identifier.Val());
        }
    } else if (childProp->isVar && (childProp->getters.empty() || childProp->setters.empty()) &&
        parentProp->TestAnyAttr(Attribute::DEFAULT, Attribute::ABSTRACT)) {
        // Currently, implemenation of default interface property must implement both getter/setter.
        diag.DiagnoseRefactor(
            DiagKindRefactor::sema_property_must_implement_both, *childProp, childProp->identifier.Val());
        childProp->EnableAttr(Attribute::HAS_BROKEN);
    }
    CheckAccessVisibility(*parentDecl, *child.decl, *child.decl);
}

bool StructInheritanceChecker::CheckReturnOverrideByGeneric(const FuncTy& parentTy, const FuncTy& childTy) const
{
    if (!Ty::IsTyCorrect(childTy.retTy) || !Ty::IsTyCorrect(parentTy.retTy)) {
        return true;
    }
    if (!childTy.retTy->IsGeneric() || parentTy.retTy == childTy.retTy) {
        return true;
    }
    // 'func foo(): I1' cannot be overridden by a function 'func foo(): T' that return generic type 'T' and 'T''s
    // upperbound is empty or all upperbounds are interface.
    auto genericTy = StaticCast<GenericsTy>(childTy.retTy.Ty());
    if (genericTy->upperBounds.empty()) {
        return false;
    }
    for (auto up : genericTy->upperBounds) {
        if (!up->IsInterface() && !up->IsGeneric()) {
            return true;
        }
    }
    return false;
}

bool StructInheritanceChecker::CheckPropImplRelation(const MemberSignature& parent, const MemberSignature& child) const
{
    return parent.thisMode == child.thisMode && typeManager.IsTyEqual(parent.ty, child.ty);
}

bool StructInheritanceChecker::CheckFuncImplRelation(const MemberSignature& parent, const MemberSignature& child) const
{
    auto parentDecl = parent.decl;
    // Caller guarantees parent and child have same astKind.
    if (!parentDecl->IsFunc()) {
        return false;
    }
    auto parentTy = parent.ty;
    auto parentFunc = RawStaticCast<FuncDecl*>(parent.decl);
    auto childFunc = RawStaticCast<const FuncDecl*>(child.decl);
    if (GetThisParamModal(*parentDecl) != GetThisParamModal(*child.decl)) {
        return false;
    }
    if (childFunc->TestAttr(Attribute::GENERIC) && parentDecl->TestAttr(Attribute::GENERIC)) {
        TypeSubst typeMapping = typeManager.GenerateGenericMappingFromGeneric(*parentFunc, *childFunc);
        parentTy = typeManager.GetInstantiatedTy(parentTy, typeMapping);
    }
    auto parentFuncTy = DynamicCast<FuncTy*>(parentTy);
    auto childFuncTy = DynamicCast<FuncTy*>(child.ty);
    bool sameSignature =
        parentFuncTy && childFuncTy && typeManager.IsFuncParameterTypesIdentical(*parentFuncTy, *childFuncTy);
    if (sameSignature) {
        CJC_ASSERT(parentFunc->funcBody && childFunc->funcBody);
        bool isParamListCorrect = !parentFunc->funcBody->paramLists.empty() && !childFunc->funcBody->paramLists.empty();
        bool inheritedByExtension = childFuncTy->retTy && parentFuncTy->retTy &&
            typeManager.HasExtensionRelation(*childFuncTy->retTy, *parentFuncTy->retTy);
        if (isParamListCorrect && !AreFuncParameterNameIdentical(*parentFunc, *childFunc)) {
            DiagnoseParameterName(diag, *parentFunc, *childFunc);
        } else if (!CheckThisTypeCompatibility(*parentFunc, *childFunc)) {
            auto diagBuilder =
                diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_not_return_this, MakeRange(childFunc->identifier));
            diagBuilder.AddNote(MakeRange(parentFunc->identifier), "the overriden function");
        } else if (AreReturnTypesCompatible(*parentFuncTy, *childFuncTy, parent.inconsistentTypes)) {
            const Decl& diagNode = childFunc->outerDecl == checkingDecls.front() ? *childFunc : *checkingDecls.front();
            CheckAccessVisibility(*parentFunc, *childFunc, diagNode);
            CheckGenericTypeArgInfo(parent, child);
        } else if (inheritedByExtension || !CheckReturnOverrideByGeneric(*parentFuncTy, *childFuncTy)) {
            // A type that does not meet the type variance relationship cannot be used as the basis for subtypes when
            // override occurs.
            auto builder = diag.Diagnose(*childFunc, DiagKind::sema_return_type_invariance, childFunc->identifier.Val(),
                parentFuncTy->retTy.String());
            builder.AddNote(*parentFunc, "cannot override/implement the following function");
            // If `diagDecl == nullptr`, both child and parent are imported which is orphan extension.
            // And error should have been reported.
        } else {
            Ptr<const FuncDecl> targetFuncDecl = parentFunc;
            std::string inconsistentTypesForDiag;
            if (!parent.inconsistentTypes.empty()) {
                inconsistentTypesForDiag = StringifyInconsistentTypes(parent.inconsistentTypes, childFuncTy->retTy);
                targetFuncDecl = childFunc;
            } else {
                inconsistentTypesForDiag = "'" + parentFuncTy->retTy.String() + "'";
            }
            auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_return_type_incompatible,
                MakeRangeForDeclIdentifier(*childFunc), childFunc->identifier.Val());
            builder.AddNote(MakeRangeForDeclIdentifier(*targetFuncDecl),
                "'" + childFuncTy->retTy.String() + "' is not a subtype of " + inconsistentTypesForDiag);
        }
        if (!childFunc->IsConst() && parentDecl->IsConst()) {
            std::string inheritance =
                checkingDecls[0]->astKind == ASTKind::EXTEND_DECL ? "extended type" : "parent class or interfaces";
            auto build = diag.DiagnoseRefactor(DiagKindRefactor::sema_inherit_member_kind_inconsistent, *childFunc,
                MakeRange(childFunc->identifier), "non-constant function", childFunc->identifier.Val(),
                "'const' function", inheritance);
            build.AddNote(*parentDecl, MakeRange(parentDecl->identifier), "found 'const' function here");
        }
    }
    return sameSignature;
}

// Struct/extend types must maintain the same mut modifier when implementing functions of the interface.
// A sub-interface must maintain the same mut modifier when overriding functions of its super interface as well,
// otherwise a struct implementing the sub-interface could bypass the check against the super interface.
void StructInheritanceChecker::CheckMutModifierCompatible(const MemberSignature& parent, const Decl& child) const
{
    auto parentDecl = parent.decl;
    // Caller guarantees parent and child have same astKind.
    if (!parentDecl->IsFunc()) {
        return;
    }
    if (parentDecl->outerDecl->astKind != ASTKind::INTERFACE_DECL) {
        return;
    }
    // Only function in structure declaration, extend of struct or interface needs to checking 'mut' attribute.
    if (auto ed = DynamicCast<ExtendDecl*>(child.outerDecl); ed) {
        if (!ed->GetTy()->IsStruct()) {
            return;
        }
    } else if (child.outerDecl->astKind != ASTKind::STRUCT_DECL &&
        child.outerDecl->astKind != ASTKind::INTERFACE_DECL) {
        return;
    }

    if (parent.conflictingMutFunc && parentDecl->TestAttr(Attribute::MUT) == child.TestAttr(Attribute::MUT)) {
        parentDecl = parent.conflictingMutFunc;
    }
    if (parentDecl->TestAttr(Attribute::MUT) != child.TestAttr(Attribute::MUT)) {
        auto& decl = child.outerDecl == checkingDecls[0] ? child : *checkingDecls[0];
        diag.Diagnose(decl, DiagKind::sema_incompatible_mut_modifier_between_struct_and_interface,
            child.identifier.Val(), parentDecl->outerDecl->identifier.Val());
    }
}

#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
std::vector<Ptr<const ExtendDecl>> StructInheritanceChecker::GetAllNeedCheckExtended()
{
    std::vector<Ptr<const ExtendDecl>> needCheckExtendDecls = {};
    // If the extend decls are all imported from same package, do not check their inheritance again.
    auto filter = [&needCheckExtendDecls](const std::set<Ptr<ExtendDecl>> extends) -> void {
        std::unordered_set<std::string> pkgNames;
        if (std::all_of(extends.cbegin(), extends.cend(), [&pkgNames](auto it) {
                pkgNames.emplace(it->fullPackageName);
                return it->TestAttr(Attribute::IMPORTED) && pkgNames.size() == 1;
            })) {
            return;
        }
        std::set<Ptr<ExtendDecl>, CmpNodeByPos> sortedExtends;
        std::copy_if(extends.begin(), extends.end(), std::inserter(sortedExtends, sortedExtends.end()),
            [](auto it) { return it->TestAttr(Attribute::PUBLIC); });
        needCheckExtendDecls.insert(needCheckExtendDecls.end(), sortedExtends.cbegin(), sortedExtends.cend());
    };
    // Collect all imported extend decls. Used for checking confliction between imported extends.
    auto extendedDecls = typeManager.GetAllExtendedDecls();
    // Use ordered set to diagnose in consistent order.
    std::set<Ptr<const InheritableDecl>, CmpNodeByPos> sorted(extendedDecls.cbegin(), extendedDecls.cend());
    for (auto extendedDecl : sorted) {
        if (extendedDecl->TestAttr(Attribute::IMPORTED, Attribute::PUBLIC)) {
            auto extends = typeManager.GetDeclExtends(*extendedDecl);
            filter(extends);
        }
    }

    // Collect all extended builtIn. Used for checking confliction between imported extends.
    auto extendedBuiltInTys = typeManager.GetAllExtendedBuiltIn();
    // Use ordered set to diagnose in consistent order.
    std::set<AST::ModalTy, CmpTyByNameModal> sortedBuiltInTys(extendedBuiltInTys.cbegin(), extendedBuiltInTys.cend());
    for (auto extendedBuiltInTy : sortedBuiltInTys) {
        auto extends = typeManager.GetBuiltinTyExtends(*extendedBuiltInTy);
        filter(extends);
    }
    return needCheckExtendDecls;
}
#endif

void StructInheritanceChecker::CheckNativeFFI(
    [[maybe_unused]] const MemberSignature& parent, [[maybe_unused]] const MemberSignature& child) const
{
#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
    const auto sameStatus = parent.decl->TestAttr(Attribute::STATIC) == child.decl->TestAttr(Attribute::STATIC) &&
        parent.decl->TestAttr(Attribute::GENERIC) == child.decl->TestAttr(Attribute::GENERIC) &&
        parent.decl->astKind == child.decl->astKind;
    const auto parentFuncTy = DynamicCast<FuncTy*>(parent.ty);
    const auto childFuncTy = DynamicCast<FuncTy*>(child.ty);
    const auto sameParams = (!parentFuncTy && !childFuncTy) ||
        (parentFuncTy && childFuncTy && parent.decl->IsFunc() && child.decl->IsFunc() &&
            typeManager.IsFuncParameterTypesIdentical(*parentFuncTy, *childFuncTy));
    if (!sameStatus || !sameParams) {
        return;
    }
    if (checkingDecls.size() > 0 && checkingDecls.back()) {
        Native::FFI::Java::CheckForeignName(diag, typeManager, parent, child, *checkingDecls.back());
        Native::FFI::ObjC::CheckForeignAnnotations(diag, typeManager, parent, child, *checkingDecls.back());
    }
#endif
}
