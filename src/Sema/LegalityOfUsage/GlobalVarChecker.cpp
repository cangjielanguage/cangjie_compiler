// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements initialization checking for global variables.
 */

#include "OverrideFunctionResolver.h"
#include "TypeCheckerImpl.h"

#include <map>
#include <unordered_map>
#include <vector>

#include "TypeCheckUtil.h"

#include "cangjie/AST/Match.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Basic/Match.h"
#include "cangjie/Utils/ConstantsUtils.h"

namespace Cangjie {
using namespace AST;
using namespace Meta;
using namespace TypeCheckUtil;

namespace {
/**
 * For each global variable `g`, we wrap it in a `DefNode`
 * and collect other global variables *MAY* be use by `g` during its initialization.
 * See @DoCollect for more details.
 * For example,
 *
 * ```
 * let g1 = foo() // g1 may use { g2 }
 * let g2 = 3     // g2 may use { }
 * let g3 = bar() // g2 may use { g1, g2 }
 * func foo() { g2 = 4 }
 * func bar() { g1 = g2 }
 * ```
 *
 * We build a def-use graph for all global variables, and do two checking phrases:
 * 1. For global variables in a same file,
 *    we check whether they are initialized in (their declaration) order.
 *    In the above example, `g2` is used before being initialized.
 *
 * 2. For global variables from different files, the checking becomes tricky:
 *    because we can reorder the initialization order of variables from different files.
 *    I.e., the checking is valid as long as we can find a valid initialization order.
 *    To enforce this checking, we attempt to find a topological order between variables.
 *
 *
 * Data structure for the def-use graph.
 */
struct DefNode;
struct UseEdge;

/**
 * Auxiliary functions
 */
bool IsGlobalOrStaticOrConstVar(const Decl& decl)
{
    if ((decl.astKind == ASTKind::VAR_DECL || decl.astKind == ASTKind::VAR_WITH_PATTERN_DECL) &&
        (decl.TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC) || decl.IsConst())) {
        return true;
    }
    return false;
}

bool IsRefGlobalOrStaticVar(const RefExpr& re)
{
    CJC_ASSERT(re.ref.target);
    return IsGlobalOrStaticOrConstVar(*re.ref.target);
}

Ptr<Decl> GetTargetIfShouldCollect(const Expr& expr)
{
    auto target = expr.GetTarget();
    if (target == nullptr) {
        return target;
    }
    // Get real used target. eg: if target is property, get real used getter or setter which is decided by expr.
    target = GetUsedMemberDecl(*target, !expr.TestAttr(Attribute::LEFT_VALUE));
    // The target only need be collected when it is funcDecl.
    return target && target->astKind == ASTKind::FUNC_DECL ? target : nullptr;
}

/**
 * A compound assignment (including the desugared `++` and `--`) reads its left value before writing it,
 * so for a property both the setter (see `GetTargetIfShouldCollect`) and the getter are used.
 */
Ptr<Decl> GetGetterIfShouldCollect(const Expr& leftValue)
{
    auto target = leftValue.GetTarget();
    if (target == nullptr || target->astKind != ASTKind::PROP_DECL) {
        return nullptr;
    }
    auto getter = GetUsedMemberDecl(*target, true);
    return getter && getter->astKind == ASTKind::FUNC_DECL ? getter : nullptr;
}

/**
 * Whether `decl` is a local variable, i.e. neither a global/static variable nor a member variable.
 */
bool IsLocalVar(const Decl& decl)
{
    return decl.astKind == ASTKind::VAR_DECL && !decl.TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC) &&
        decl.outerDecl == nullptr;
}

/**
 * Whether `decl` is a member variable, i.e. it belongs to a class, struct, interface or enum.
 */
bool IsMemberVar(const Decl& decl)
{
    return decl.astKind == ASTKind::VAR_DECL && decl.outerDecl != nullptr && !decl.TestAttr(Attribute::GLOBAL);
}

/**
 * Whether `decl` is a local, member, global or static variable whose lambda values are tracked.
 * Variables of primitive, tuple, struct, array, pointer, class or Nothing types cannot hold
 * function values, so tracking them would only waste time.
 */
bool IsLambdaTrackedVar(const Decl& decl)
{
    if (!(IsLocalVar(decl) || IsMemberVar(decl) || IsGlobalOrStaticVar(decl))) {
        return false;
    }
    auto ty = decl.GetTy();
    if (!ty) {
        return true;
    }
    if (ty->IsPrimitive() || ty->IsNothing() || ty->IsTuple() || ty->IsStruct() || ty->IsArray() ||
        ty->kind == TypeKind::TYPE_VARRAY || ty->IsPointer() || ty->IsCString() || ty->IsClass()) {
        return false;
    }
    return true;
}

/**
 * Return the variable referenced directly by `expr` when the expression is a function value read
 * rather than a call.
 */
Ptr<Decl> GetAliasedVarTarget(const Expr& expr)
{
    if (auto re = DynamicCast<const RefExpr*>(&expr)) {
        return re->ref.target;
    }
    if (auto ma = DynamicCast<const MemberAccess*>(&expr)) {
        return ma->target;
    }
    return nullptr;
}

/**
 * Only functions whose bodies are not available here can be ignored: imported ones and foreign (FFI) ones.
 * An `unsafe` function implemented in Cangjie is analyzed like any other function,
 * since calling it during the initialization may read uninitialized global variables as well.
 */
inline bool CanBeIgnored(const Decl& decl)
{
    return decl.TestAttr(Attribute::IMPORTED) || IsExternalForeign(decl);
}

bool IsInSameFile(const Node& n1, const Node& n2)
{
    if (n1.astKind == ASTKind::FILE || n2.astKind == ASTKind::FILE) {
        return false;
    }
    return n1.curFile && n2.curFile && n1.curFile->fileHash == n2.curFile->fileHash;
}

/**
 * A wrapper of `DefNode` with `RefExpr`.
 * The `RefExpr` records the position where the `DefNode` is used
 * and it's used for a better error reporting.
 */
struct UseEdge {
    const Node& refNode;
    const Position refPos;
    std::string refName;
    DefNode& node;

    explicit UseEdge(DefNode& n);
    UseEdge(const Node& node, const Position& pos, const std::string& name, DefNode& n)
        : refNode(node), refPos(pos), refName(name), node(n)
    {
    }
};

/**
 * The concept of tri-color marking is borrowed from tracing garbage collection.
 * The white set is the set of objects that are candidates for having their memory recycled.
 * The black set is the set of objects that can be shown to have no outgoing references to objects in the white set,
 * and to be reachable from the roots. Objects in the black set are not candidates for collection.
 * The grey set contains all objects reachable from the roots but yet to be scanned for references to "white" objects.
 * Since they are known to be reachable from the roots, they cannot be garbage-collected and will end up
 * in the black set after being scanned.
 */
enum class Color {
    WHITE,
    BLACK,
    GRAY,
};

/**
 * A `DefNode` is a wrapper of `VarDecl` with `UseEdge`s.
 * The `visitOrder` field ensures that:
 *   if two variable `a` and `b` are defined in the same file and `a` is defined first;
 *   then, `a.visitOrder` < `b.visitOrder`.
 */
struct DefNode {
    const Decl& var;
    std::vector<UseEdge> usage;  // Current variable uses other variables.
    std::vector<UseEdge> usedBy; // Current variable is used by other variables.
    int visitOrder = -1;         // This field reflects the declaration order of current variable in the file
    Color color{Color::WHITE};

    explicit DefNode(const Decl& v) : var(v)
    {
    }
};

UseEdge::UseEdge(DefNode& n) : refNode(n.var), node(n)
{
}

class VarWithPatternDeclMap {
public:
    void Add(const VarWithPatternDecl& vpd)
    {
        if (!Utils::In(&vpd, cachedVPDs)) {
            ConstWalker(&vpd, [this, &vpd](auto node) {
                if (node->astKind == ASTKind::VAR_DECL) {
                    outerVPDMap.emplace(StaticCast<VarDecl*>(node), &vpd);
                    return VisitAction::SKIP_CHILDREN;
                }
                return VisitAction::WALK_CHILDREN;
            }).Walk();
            cachedVPDs.emplace(&vpd);
        }
    }

    Ptr<const VarWithPatternDecl> GetOuterVPD(const VarDecl& vd) const
    {
        auto iter = outerVPDMap.find(&vd);
        if (iter == outerVPDMap.cend()) {
            return nullptr;
        }
        return iter->second;
    }

private:
    std::unordered_set<Ptr<const VarWithPatternDecl>> cachedVPDs;
    std::unordered_map<Ptr<const VarDecl>, Ptr<const VarWithPatternDecl>> outerVPDMap;
};

/**
 * The def-use graph
 */
struct DefUseGraph {
    DefNode& GetOrBuildNode(const Decl& var)
    {
        Ptr<const Decl> vda = &var;
        if (auto vpd = DynamicCast<const VarWithPatternDecl*>(vda)) {
            vpdMap.Add(*vpd);
        } else if (auto vd = DynamicCast<const VarDecl*>(vda)) {
            auto outerVPD = vpdMap.GetOuterVPD(*vd);
            if (outerVPD != nullptr) {
                vda = outerVPD;
            }
        }
        auto it = nodes.find(vda);
        if (it != nodes.cend()) {
            return *it->second;
        }
        auto node = MakeOwned<DefNode>(*vda);
        auto rawPtr = node.get();
        nodes[vda] = std::move(node);
        return *rawPtr;
    }

    void RegisterPatternDecl(const Decl& decl)
    {
        if (auto vpd = DynamicCast<const VarWithPatternDecl*>(&decl); vpd && IsGlobalOrStaticOrConstVar(*vpd)) {
            vpdMap.Add(*vpd);
        }
    }

    void RegisterPatterns(const Decl& decl)
    {
        RegisterPatternDecl(decl);
        if (decl.astKind == ASTKind::CLASS_DECL || decl.astKind == ASTKind::STRUCT_DECL) {
            for (auto member : decl.GetMemberDeclPtrs()) {
                RegisterPatternDecl(*member);
            }
        }
    }

    void AddEdge(const Decl& user, const VarDeclAbstract& used, const Expr& refExpr)
    {
        auto& userNode = GetOrBuildNode(user);
        auto& usedNode = GetOrBuildNode(used);
        Position pos;
        std::string refName;
        if (auto re = DynamicCast<const RefExpr*>(&refExpr); re) {
            pos = re->begin;
            refName = re->ref.identifier;
        } else if (auto ma = DynamicCast<const MemberAccess*>(&refExpr); ma) {
            pos = ma->field.Begin();
            refName = ma->field;
        } else {
            CJC_ABORT();
        }
        userNode.usage.emplace_back(refExpr, pos, refName, usedNode);
        usedNode.usedBy.emplace_back(refExpr, pos, refName, userNode);
    }

    void AddEdge(const Decl& user, const VarDeclAbstract& used)
    {
        auto& userNode = GetOrBuildNode(user);
        auto& usedNode = GetOrBuildNode(used);
        userNode.usage.emplace_back(usedNode);
        usedNode.usedBy.emplace_back(userNode);
    }
    std::map<Ptr<const Decl>, OwnedPtr<DefNode>, CmpNodeByPos> nodes;
    VarWithPatternDeclMap vpdMap;
};

class GlobalVarChecker {
public:
    GlobalVarChecker(DiagnosticEngine& d, TypeManager& tm) : diag(d), typeManager(tm), resolver(tm)
    {
    }
    void CollectOverridingMembers(const Package& package);
    void DoCollect(const Package& package);
    void RegisterLambdaAssignments(const Package& package);
    void RegisterLambdaNode(Ptr<const Node> node);
    void DoCheck(const Package& package);

    ~GlobalVarChecker()
    {
        currentNode = nullptr;
    }

private:
    template <typename DeclType> void CollectForStaticVar(const Decl& structDecl);
    VisitAction CollectAssignment(const AssignExpr& ae, std::queue<Ptr<const Node>>& worklist);
    void CollectLeftValueUsage(const AssignExpr& ae, std::queue<Ptr<const Node>>& worklist);
    void CollectLambdasOfVar(const Decl& var, std::queue<Ptr<const Node>>& worklist);
    void CollectLambdasOfDecl(const Decl& var, std::queue<Ptr<const Node>>& worklist,
        std::vector<Ptr<const Decl>>& pending);
    VisitAction CollectReference(const RefExpr& re, std::queue<Ptr<const Node>>& worklist);
    VisitAction CollectMember(const MemberAccess& ma, std::queue<Ptr<const Node>>& worklist);
    void CollectForVar(const Decl& decl);
    void CollectVarUsageBFS(const Node& node);
    void CollectVarUsageBFSImpl(const Node& node, std::queue<Ptr<const Node>>& worklist);
    void CollectForStaticInit(const FuncDecl& staticInit, const std::unordered_set<Ptr<Decl>>& staticVars);
    std::vector<Ptr<VarDecl>> GetDefaultInitVariables(Decl& outerDecl) const;
    template <ASTKind Kind> std::vector<Ptr<VarDecl>> GetDefaultInitVariablesInStruct(Decl& structDecl) const;
    void CollectInRefExpr(const AST::RefExpr& re);
    VisitAction CollectFunction(const FuncDecl& fd, std::queue<Ptr<const Node>>& worklist);
    void CollectInitializer(const Node& node, std::queue<Ptr<const Node>>& worklist);
    void CollectDispatchTargets(Ptr<const Node> node, std::queue<Ptr<const Node>>& worklist) const;
    void AddOverride(InheritableDecl& receiver, Decl& base, Decl& member);
    void AddOverrideForInstances(Decl& base, Decl& member, const std::set<DataTy>& instances);
    bool GetBaseInstances(InheritableDecl& receiver, Decl& base, std::set<DataTy>& instances);
    bool MatchOverrides(InheritableDecl& receiver, Decl& base, const std::vector<Ptr<Decl>>& members);
    void CollectInterfaceImpl(InheritableDecl& receiver, Decl& base, const std::vector<Ptr<ClassLikeDecl>>& supers,
        const std::vector<Ptr<Decl>>& members);
    bool MatchInheritedMembers(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base,
        const std::vector<Ptr<Decl>>& members, std::set<DataTy>& unresolved);
    bool MatchInheritedMembersFirst(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base);
    bool MatchFirstInType(InheritableDecl& receiver, Ptr<InheritableDecl> type, Decl& base);
    void MatchInheritedInstances(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base,
        std::set<DataTy>& unresolved, bool& found);
    void MatchInstancesInType(InheritableDecl& receiver, Ptr<InheritableDecl> type, Decl& base,
        std::set<DataTy>& unresolved, bool& found);
    void MatchInstancesInExtensions(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base,
        std::set<DataTy>& unresolved, bool& found, std::unordered_set<Ptr<InheritableDecl>>& seen);
    std::set<DataTy> GetMatchingInstances(
        InheritableDecl& receiver, Decl& member, Decl& base, const std::set<DataTy>& instances);
    bool IsOverriddenDefault(InheritableDecl& receiver, Decl& member, const std::vector<Ptr<Decl>>& defaults);
    void MatchInterfaceDefault(InheritableDecl& receiver, Decl& base, const std::vector<Ptr<ClassLikeDecl>>& supers,
        const std::set<DataTy>* unresolved);
    void CollectInterfaceDefaults(InheritableDecl& receiver, Decl& base, const ClassLikeDecl& super,
        const std::set<DataTy>* unresolved, std::vector<Ptr<Decl>>& defaults,
        std::unordered_map<Ptr<Decl>, std::set<DataTy>>& defaultInstances);
    bool MatchesInheritedMember(InheritableDecl& receiver, Decl& member, Decl& base);
    bool MatchesInheritedProperty(
        InheritableDecl& receiver, const PropDecl& member, const PropDecl& base, DataTy baseInstance);
    bool MatchesInheritedProperty(InheritableDecl& receiver, const PropDecl& member, const PropDecl& base);
    bool MatchesInheritedSignature(
        InheritableDecl& receiver, FuncDecl& member, FuncDecl& base, DataTy baseInstance);
    bool MatchesInheritedSignature(InheritableDecl& receiver, FuncDecl& member, FuncDecl& base);
    bool MatchesOverrideInstance(InheritableDecl& receiver, Decl& member, Decl& base, DataTy baseInstance);
    void CollectOverrides(InheritableDecl& type);
    void CollectOverridingImpls(const Expr& expr, std::queue<Ptr<const Node>>& worklist, bool compound = false) const;
    void CollectInMemberAccessExpr(const MemberAccess& ma);
    bool CheckInSameFile() const;
    bool CheckVarUsageForDefNode(const DefNode& defNode) const;
    void CheckCrossFile(const Package& package);
    void AddInitializationOrderEdge(const File& file);
    void CheckByToposort();
    bool ToposortDFS(DefNode& node);

    DiagnosticEngine& diag;
    TypeManager& typeManager;
    OverrideFunctionResolver resolver;
    DefUseGraph graph;
    Ptr<DefNode> currentNode{nullptr};
    int visitOrder = 0;
    /** Lambdas assigned to local, member, global or static variables, pre-registered before collection. */
    std::unordered_map<Ptr<const Decl>, std::vector<Ptr<const LambdaExpr>>> lambdaAssignments;
    /** For a variable initialized or assigned from another function value variable, maps to the source. */
    std::unordered_map<Ptr<const Decl>, std::vector<Ptr<const Decl>>> lambdaAliases;
    struct OverrideCandidate {
        Ptr<Decl> member;
        // Empty if no instance restriction is available. Otherwise, instances may contain type parameters.
        std::vector<DataTy> ownerInstances;
    };
    // Members of the package that may override or implement a member of a super type.
    std::unordered_map<Ptr<const Decl>, std::vector<OverrideCandidate>> overridingMembers;
};

void GlobalVarChecker::DoCollect(const Package& package)
{
    // Pre-register lambda assignments from the whole package so results do not depend on
    // traversal order. At this point functions reached during initialization are unknown,
    // so assignments in functions not called during initialization are included conservatively.
    RegisterLambdaAssignments(package);
    // Register all global and static pattern declarations (e.g. `let (a, b) = ...`) first,
    // so that a variable bound by a pattern is mapped to its pattern declaration
    // even when it is used before the pattern declaration is visited.
    for (auto& file : package.files) {
        if (file == nullptr) {
            continue;
        }
        for (auto& decl : file->decls) {
            CJC_ASSERT(decl);
            graph.RegisterPatterns(*decl);
        }
    }
    for (auto& file : package.files) {
        if (file == nullptr) {
            continue;
        }
        // For each global or static variable,
        // we collect dependent variables it may use during its initialization.
        for (auto& decl : file->decls) {
            CJC_ASSERT(decl);
            if (IsGlobalOrStaticOrConstVar(*decl)) {
                CollectForVar(*decl);
            } else if (decl->astKind == ASTKind::CLASS_DECL) {
                CollectForStaticVar<ClassDecl>(*decl);
            } else if (decl->astKind == ASTKind::STRUCT_DECL) {
                CollectForStaticVar<StructDecl>(*decl);
            }
        }
    }
}

/**
 * For each global variable, we collect all other global variables it MAY use during the initialization.
 * With a conservative strategy, the collecting phrase analyzes recursively all functions it refers,
 * i.e., it conducts a context-insensitive reachability analysis.
 *
 * ```
 * let g1 = foo() // g1 may use { g2 } though it will not use g2 actually.
 * let g2 = 3     // g2 may use { }
 * func foo() { let _ = bar // NO calling }
 * func bar() { g2 = 4 }
 */
void GlobalVarChecker::CollectForVar(const Decl& decl)
{
    auto& varDecl = StaticCast<const VarDeclAbstract&>(decl);
    CJC_ASSERT(varDecl.TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC) || varDecl.IsConst());
    currentNode = &graph.GetOrBuildNode(varDecl);
    currentNode->visitOrder = visitOrder++;
    CollectVarUsageBFS(varDecl);
}

void GlobalVarChecker::CollectForStaticInit(const FuncDecl& staticInit, const std::unordered_set<Ptr<Decl>>& staticVars)
{
    std::unordered_set<Ptr<Decl>> visited;
    std::function<VisitAction(Ptr<Node>)> preVisit = [this, &preVisit, &visited, &staticVars](auto node) {
        if (auto expr = DynamicCast<Expr*>(node); expr && expr->desugarExpr) {
            Walker(expr->desugarExpr.get(), preVisit).Walk();
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto ae = DynamicCast<AssignExpr*>(node); ae && ae->leftValue && ae->rightExpr) {
            auto target = DynamicCast<VarDecl*>(ae->leftValue->GetTarget());
            if (target && staticVars.count(target) != 0 && visited.count(target) == 0) {
                target->EnableAttr(AST::Attribute::INITIALIZED);
                bool isLet = !target->isVar;
                bool isCommon = target->TestAttr(AST::Attribute::COMMON);
                bool isStatic = target->TestAttr(AST::Attribute::STATIC);
                if (isLet && isCommon && isStatic) {
                    diag.DiagnoseRefactor(DiagKindRefactor::sema_common_static_let_cant_be_initialized_in_static_init,
                        *node, target->identifier.Val());
                }
                currentNode = &graph.GetOrBuildNode(*target);
                // Update visitOrder when initializing static members inside static init.
                currentNode->visitOrder = visitOrder++;
                CollectVarUsageBFS(*ae->rightExpr);
                visited.emplace(target);
                return VisitAction::SKIP_CHILDREN;
            }
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(staticInit.funcBody.get(), preVisit).Walk();
    currentNode = &graph.GetOrBuildNode(staticInit);
    currentNode->visitOrder = visitOrder++;
    CollectVarUsageBFS(staticInit);
}

/**
 * Collect all static variables in the class or struct.
 * DeclType will be `ClassDecl` or `StructDecl`.
 */
template <typename DeclType> void GlobalVarChecker::CollectForStaticVar(const Decl& structDecl)
{
    auto* outerDecl = StaticCast<const DeclType*>(&structDecl);
    CJC_NULLPTR_CHECK(outerDecl->body);
    std::unordered_set<Ptr<Decl>> uninitStaticVars;
    Ptr<FuncDecl> staticInit = nullptr;
    for (auto& decl : outerDecl->body->decls) {
        // `private static let $init = static.init()` is generated by desugaring for the static initializer,
        // which is checked by `CollectForStaticInit` in source order instead.
        if (decl->identifier == STATIC_INIT_VAR) {
            continue;
        }
        if (IsGlobalOrStaticOrConstVar(*decl)) {
            CollectForVar(*decl);
            if (auto vd = DynamicCast<VarDecl*>(decl.get()); vd && !vd->initializer) {
                uninitStaticVars.emplace(decl.get());
            }
        } else if (auto fd = DynamicCast<FuncDecl*>(decl.get()); fd && IsStaticInitializer(*fd)) {
            staticInit = fd;
        }
    }
    if (staticInit != nullptr) {
        // Static constructor is used to initialize static member variables,
        // we should collect usage inside 'static init' after all static member has been collected.
        CollectForStaticInit(*staticInit, uninitStaticVars);
    }
}

template <ASTKind Kind>
std::vector<Ptr<VarDecl>> GlobalVarChecker::GetDefaultInitVariablesInStruct(Decl& structDecl) const
{
    std::vector<Ptr<VarDecl>> result;
    auto outerDecl = StaticAs<Kind>(&structDecl);
    CJC_NULLPTR_CHECK(outerDecl->body);
    for (auto& decl : outerDecl->body->decls) {
        if (decl && decl->astKind == ASTKind::VAR_DECL && !decl->TestAttr(Attribute::STATIC)) {
            result.push_back(StaticAs<ASTKind::VAR_DECL>(decl.get()));
        }
    }
    return result;
}

std::vector<Ptr<VarDecl>> GlobalVarChecker::GetDefaultInitVariables(Decl& outerDecl) const
{
    if (outerDecl.astKind == ASTKind::CLASS_DECL) {
        return GetDefaultInitVariablesInStruct<ASTKind::CLASS_DECL>(outerDecl);
    } else if (outerDecl.astKind == ASTKind::STRUCT_DECL) {
        return GetDefaultInitVariablesInStruct<ASTKind::STRUCT_DECL>(outerDecl);
    }
    return std::vector<Ptr<VarDecl>>();
}

void GlobalVarChecker::CollectVarUsageBFS(const Node& node)
{
    std::queue<Ptr<const Node>> worklist;
    std::set<Ptr<const Node>> visited;
    worklist.push(&node);
    while (!worklist.empty()) {
        auto currNode = worklist.front();
        worklist.pop();
        if (visited.count(currNode) > 0) {
            continue;
        }
        visited.insert(currNode);
        CollectVarUsageBFSImpl(*currNode, worklist);
    }
}

void GlobalVarChecker::RegisterLambdaAssignments(const Package& package)
{
    std::function<VisitAction(Ptr<const Node>)> visitor = [this, &visitor](Ptr<const Node> node) {
        if (auto expr = DynamicCast<Expr*>(node); expr && expr->desugarExpr) {
            Walker(expr->desugarExpr.get(), visitor).Walk();
            return VisitAction::SKIP_CHILDREN;
        }
        RegisterLambdaNode(node);
        return VisitAction::WALK_CHILDREN;
    };
    for (auto& file : package.files) {
        if (file == nullptr) {
            continue;
        }
        ConstWalker walker(file.get(), visitor);
        walker.Walk();
    }
}

void GlobalVarChecker::RegisterLambdaNode(Ptr<const Node> node)
{
    if (auto ae = DynamicCast<const AssignExpr*>(node); ae && ae->leftValue && ae->rightExpr) {
        auto lhs = ae->leftValue->GetTarget();
        if (!lhs || !IsLambdaTrackedVar(*lhs)) {
            return;
        }
        if (ae->rightExpr->astKind == ASTKind::LAMBDA_EXPR) {
            lambdaAssignments[lhs].push_back(ae->rightExpr.get().StaticCast<const LambdaExpr>());
            return;
        }
        if (auto src = GetAliasedVarTarget(*ae->rightExpr); src && IsLambdaTrackedVar(*src)) {
            lambdaAliases[lhs].push_back(src);
        }
        return;
    }
    if (auto vd = DynamicCast<const VarDecl*>(node); vd && vd->initializer && IsLambdaTrackedVar(*vd)) {
        if (auto src = GetAliasedVarTarget(*vd->initializer); src && IsLambdaTrackedVar(*src)) {
            lambdaAliases[vd].push_back(src);
        }
    }
}

VisitAction GlobalVarChecker::CollectAssignment(const AssignExpr& ae,
    std::queue<Ptr<const Node>>& worklist)
{
    if (ae.rightExpr && ae.rightExpr->astKind != ASTKind::LAMBDA_EXPR) {
        worklist.push(ae.rightExpr.get());
    }
    // Left value of assignExpr may be property which should be collected.
    if (auto target = ae.leftValue ? GetTargetIfShouldCollect(*ae.leftValue) : nullptr) {
        worklist.push(target);
    }
    if (auto getter = ae.isCompound && ae.leftValue ? GetGetterIfShouldCollect(*ae.leftValue) : nullptr) {
        worklist.push(getter);
    }
    CollectLeftValueUsage(ae, worklist);
    return VisitAction::SKIP_CHILDREN;
}

void GlobalVarChecker::CollectLeftValueUsage(const AssignExpr& ae,
    std::queue<Ptr<const Node>>& worklist)
{
    if (!ae.leftValue) {
        return;
    }
    // A compound assignment reads its left value before writing it.
    if (ae.isCompound) {
        worklist.push(ae.leftValue.get());
        return;
    }
    // A member left value reads the object it belongs to even for a simple assignment.
    // Assigning to a variable as a whole is not a use of it.
    if (auto ma = DynamicCast<const MemberAccess*>(ae.leftValue.get()); ma) {
        if (ma->baseExpr) {
            worklist.push(ma->baseExpr.get());
        }
        return;
    }
    // A subscript left value reads its base expression and its indices.
    auto se = DynamicCast<const SubscriptExpr*>(ae.leftValue.get());
    if (!se) {
        return;
    }
    if (se->baseExpr) {
        worklist.push(se->baseExpr.get());
    }
    for (auto& index : se->indexExprs) {
        if (index) {
            worklist.push(index.get());
        }
    }
}

void GlobalVarChecker::CollectLambdasOfVar(const Decl& var,
    std::queue<Ptr<const Node>>& worklist)
{
    std::vector<Ptr<const Decl>> pending{&var};
    std::unordered_set<Ptr<const Decl>> visited;
    while (!pending.empty()) {
        auto current = pending.back();
        pending.pop_back();
        if (!current || !visited.insert(current).second) {
            continue;
        }
        CollectLambdasOfDecl(*current, worklist, pending);
    }
}

void GlobalVarChecker::CollectLambdasOfDecl(const Decl& var,
    std::queue<Ptr<const Node>>& worklist, std::vector<Ptr<const Decl>>& pending)
{
    if (auto vd = DynamicCast<const VarDecl*>(&var); vd && vd->initializer &&
        vd->initializer->astKind == ASTKind::LAMBDA_EXPR) {
        worklist.push(vd->initializer.get());
    }
    if (auto it = lambdaAssignments.find(&var); it != lambdaAssignments.end()) {
        for (auto lambda : it->second) {
            worklist.push(lambda);
        }
    }
    if (auto it = lambdaAliases.find(&var); it != lambdaAliases.end()) {
        for (auto src : it->second) {
            pending.push_back(src);
        }
    }
}

VisitAction GlobalVarChecker::CollectReference(const RefExpr& re,
    std::queue<Ptr<const Node>>& worklist)
{
    CollectInRefExpr(re);
    // If referring a function or property, collect recursively.
    if (auto target = GetTargetIfShouldCollect(re)) {
        worklist.push(target);
    }
    // If referring a local variable initialized or assigned by a lambda, collect the lambda.
    // The lambda is analyzed when the variable is referred, not only when it is called, because
    // it may escape and be called later. This is conservative and also analyzes a function value
    // which is only stored and never called.
    if (re.ref.target && IsLocalVar(*re.ref.target)) {
        CollectLambdasOfVar(*re.ref.target, worklist);
    }
    // A member variable accessed through implicit this, or a global/static function value variable,
    // is also a RefExpr; analyze its lambda on any reference as well.
    if (re.ref.target && (IsMemberVar(*re.ref.target) || IsGlobalOrStaticVar(*re.ref.target))) {
        CollectLambdasOfVar(*re.ref.target, worklist);
    }
    return VisitAction::SKIP_CHILDREN;
}

VisitAction GlobalVarChecker::CollectMember(const MemberAccess& ma,
    std::queue<Ptr<const Node>>& worklist)
{
    if (auto target = GetTargetIfShouldCollect(ma)) {
        worklist.push(target);
    }
    CollectInMemberAccessExpr(ma);
    // A package-qualified global variable (e.g. pkg.fn) is also a MemberAccess.
    // A member or global/static variable may hold a lambda. Analyze it on any reference, including reads which
    // pass the function value elsewhere, since it may be called after escaping.
    if (ma.target && (IsMemberVar(*ma.target) || IsGlobalOrStaticVar(*ma.target))) {
        CollectLambdasOfVar(*ma.target, worklist);
    }
    return VisitAction::WALK_CHILDREN;
}

void GlobalVarChecker::CollectVarUsageBFSImpl(const Node& node, std::queue<Ptr<const Node>>& worklist)
{
    std::function<VisitAction(Ptr<const Node>)> visitor = [this, &worklist, &visitor](Ptr<const Node> n) {
        if (auto expr = DynamicCast<Expr*>(n); expr && expr->desugarExpr) {
            Walker(expr->desugarExpr.get(), visitor).Walk();
            return VisitAction::SKIP_CHILDREN;
        }
        CollectDispatchTargets(n, worklist);
        switch (n->astKind) {
            case ASTKind::FUNC_DECL:
                return CollectFunction(StaticCast<const FuncDecl&>(*n), worklist);
            // Since a lambda expression may capture a global/static variable but not called immediately,
            // there is no need to analyze the lambda expr.
            // E.g., if a lambda expr is assigned: `a = { global_x }`,
            // we should analyze it only when `a()` where `a` ref to the lambda expr.
            // However, this pattern can only be guranteed for VarDecl and AssignExpr.
            // For a local variable, the lambda is analyzed where the variable is referred (see `REF_EXPR`),
            // since the lambda may be called right away or escape the function and be called later.
            // If a lambda is passed as an argument, it's hard to analyze whether it is called or not,
            // so we treat lambda exprs (as arguments) called conservatively.
            case ASTKind::VAR_DECL:
            case ASTKind::VAR_WITH_PATTERN_DECL: {
                CollectInitializer(*n, worklist);
                return VisitAction::SKIP_CHILDREN;
            }
            case ASTKind::ASSIGN_EXPR:
                return CollectAssignment(StaticCast<const AssignExpr&>(*n), worklist);
            case ASTKind::MEMBER_ACCESS:
                return CollectMember(StaticCast<const MemberAccess&>(*n), worklist);
            case ASTKind::REF_EXPR:
                return CollectReference(StaticCast<const RefExpr&>(*n), worklist);
            default:
                return VisitAction::WALK_CHILDREN;
        }
    };
    ConstWalker walker(&node, visitor);
    walker.Walk();
}

/**
 * A call to an interface function, an open or abstract function, or a static function of an interface via a generic
 * type (`T.f()`) is dispatched dynamically, so the function that is actually executed may be any member overriding or
 * implementing it. Collect all such members in the package conservatively.
 */
void GlobalVarChecker::CollectOverridingMembers(const Package& package)
{
    for (auto& file : package.files) {
        if (!file) {
            continue;
        }
        for (auto& decl : file->decls) {
            if (auto type = DynamicCast<InheritableDecl*>(decl.get())) {
                CollectOverrides(*type);
            }
        }
    }
}

void GlobalVarChecker::CollectOverrides(InheritableDecl& type)
{
    auto members = type.GetMemberDeclPtrs();
    for (auto member : members) {
        if (auto nested = DynamicCast<InheritableDecl*>(member)) {
            CollectOverrides(*nested);
        }
    }
    auto supers = type.GetAllSuperDecls();
    for (auto super : supers) {
        if (super == &type) {
            continue;
        }
        for (auto base : super->GetMemberDeclPtrs()) {
            if (!base->IsFuncOrProp() || base->TestAttr(Attribute::PRIVATE) || !IsVirtualMember(*base)) {
                continue;
            }
            if (!Is<InterfaceDecl>(super) || Is<InterfaceDecl>(&type)) {
                MatchOverrides(type, *base, members);
                continue;
            }
            CollectInterfaceImpl(type, *base, supers, members);
        }
    }
}

void GlobalVarChecker::CollectInitializer(const Node& node, std::queue<Ptr<const Node>>& worklist)
{
    if (auto var = DynamicCast<const VarDecl*>(&node)) {
        if (var->initializer && var->initializer->astKind != ASTKind::LAMBDA_EXPR) {
            worklist.push(var->initializer.get());
        }
    } else {
        const auto& pattern = StaticCast<const VarWithPatternDecl&>(node);
        if (pattern.initializer) {
            worklist.push(pattern.initializer.get());
        }
    }
}

VisitAction GlobalVarChecker::CollectFunction(const FuncDecl& fd,
    std::queue<Ptr<const Node>>& worklist)
{
    if (CanBeIgnored(fd)) {
        return VisitAction::SKIP_CHILDREN;
    } else if (!fd.outerDecl || !IsInstanceConstructor(fd)) {
        return VisitAction::WALK_CHILDREN;
    }
    // If the function is a constructor, we add member variables with
    // default initializations into the worklist because
    // initializers will not be inlined into the constructor (in the AST).
    // For the example code: `var g = 3; def-class A { let a = g; init(){} } `
    // When the function is `init`, we should add `a = g` into the worklist as well.
    for (auto varDecl : GetDefaultInitVariables(*fd.outerDecl)) {
        worklist.push(varDecl);
    }
    return VisitAction::WALK_CHILDREN;
}

void GlobalVarChecker::CollectDispatchTargets(Ptr<const Node> node, std::queue<Ptr<const Node>>& worklist) const
{
    if (auto ae = DynamicCast<const AssignExpr*>(node); ae && ae->leftValue) {
        CollectOverridingImpls(*ae->leftValue, worklist, ae->isCompound);
    } else if (auto ref = DynamicCast<const NameReferenceExpr*>(node)) {
        CollectOverridingImpls(*ref, worklist);
    }
}

bool IsOverrideCandidate(const Decl& base, const Decl& member)
{
    return member.astKind == base.astKind && member.identifier == base.identifier &&
        !member.TestAttr(Attribute::PRIVATE) && member.TestAttr(Attribute::STATIC) == base.TestAttr(Attribute::STATIC);
}

bool IsClosedType(DataTy ty)
{
    return Ty::IsTyCorrect(ty) && !ty->HasGeneric() && !ty->HasPlaceholder();
}

bool GlobalVarChecker::GetBaseInstances(InheritableDecl& receiver, Decl& base, std::set<DataTy>& instances)
{
    instances.clear();
    if (!Is<ClassLikeDecl>(base.outerDecl) || base.outerDecl->DataTy()->typeArgs.empty()) {
        return false;
    }
    // Project the receiver's declared parents, including an extension's own interface list.
    for (auto& parent : receiver.inheritedTypes) {
        auto projected = Promotion(typeManager).Promote(parent->DataTy(), base.outerDecl->DataTy());
        // Match each projection independently, even if it still contains type parameters.
        for (auto instance : projected) {
            if (Ty::IsTyCorrect(instance) && !instance->HasPlaceholder()) {
                instances.insert(instance);
            }
        }
    }
    return !instances.empty();
}

void GlobalVarChecker::AddOverrideForInstances(Decl& base, Decl& member, const std::set<DataTy>& instances)
{
    auto& candidate = overridingMembers[&base].emplace_back(OverrideCandidate{&member, {}});
    candidate.ownerInstances.assign(instances.begin(), instances.end());
}

void GlobalVarChecker::AddOverride(InheritableDecl& receiver, Decl& base, Decl& member)
{
    auto& candidate = overridingMembers[&base].emplace_back(OverrideCandidate{&member, {}});
    std::set<DataTy> instances;
    if (!GetBaseInstances(receiver, base, instances)) {
        return;
    }
    // Keep only instances whose member signature matches this candidate.
    for (auto& instance : instances) {
        if (MatchesOverrideInstance(receiver, member, base, instance)) {
            candidate.ownerInstances.push_back(instance);
        }
    }
}

bool GlobalVarChecker::MatchOverrides(InheritableDecl& receiver, Decl& base, const std::vector<Ptr<Decl>>& members)
{
    bool matched = false;
    for (auto member : members) {
        if (!IsOverrideCandidate(base, *member)) {
            continue;
        }
        // Properties cannot be overloaded. For functions compare instantiated signatures.
        if (base.astKind == ASTKind::PROP_DECL ||
            resolver.IsImplementationFunc(*StaticCast<FuncDecl*>(member), StaticCast<FuncDecl&>(base))) {
            AddOverride(receiver, base, *member);
            matched = true;
        }
    }
    return matched;
}

bool GlobalVarChecker::MatchesInheritedSignature(
    InheritableDecl& receiver, FuncDecl& member, FuncDecl& base, DataTy baseInstance)
{
    if (!member.outerDecl || !base.outerDecl || !member.GetTy()->IsFunc() || !base.GetTy()->IsFunc() ||
        member.TestAttr(Attribute::GENERIC) != base.TestAttr(Attribute::GENERIC)) {
        return false;
    }
    // The interface can be introduced by a subclass or extension rather than the method's declaring type.
    auto mapping = Promotion(typeManager).GetPromoteTypeMapping(receiver.DataTy(), member.outerDecl->DataTy());
    MemberFuncWithInstTys candidate{&member, {}};
    for (auto ty : typeManager.GetInstantiatedTys(member.DataTy(), mapping)) {
        if (auto func = DynamicCast<FuncTy*>(ty)) {
            candidate.second.insert(func);
        }
    }
    return Ty::IsTyCorrect(resolver.GetMatchedFuncInstTyByGivenTarget(candidate, base, baseInstance));
}

bool GlobalVarChecker::MatchesInheritedSignature(InheritableDecl& receiver, FuncDecl& member, FuncDecl& base)
{
    return MatchesInheritedSignature(receiver, member, base, receiver.DataTy());
}

bool GlobalVarChecker::MatchesInheritedProperty(
    InheritableDecl& receiver, const PropDecl& member, const PropDecl& base, DataTy baseInstance)
{
    if (!member.outerDecl || !base.outerDecl || !base.GetTy().IsCorrect() || member.isVar != base.isVar ||
        GetThisParamModal(member) != GetThisParamModal(base)) {
        return false;
    }
    Promotion promotion(typeManager);
    auto memberMapping = promotion.GetPromoteTypeMapping(receiver.DataTy(), member.outerDecl->DataTy());
    auto baseMapping = promotion.GetPromoteTypeMapping(baseInstance, base.outerDecl->DataTy());
    auto memberTypes = typeManager.GetInstantiatedTys(member.DataTy(), memberMapping);
    auto baseTypes = typeManager.GetInstantiatedTys(base.DataTy(), baseMapping);
    for (auto memberTy : memberTypes) {
        if (std::any_of(baseTypes.begin(), baseTypes.end(),
            [&](auto baseTy) { return typeManager.IsTyEqual(memberTy, baseTy); })) {
            return true;
        }
    }
    return false;
}

bool GlobalVarChecker::MatchesInheritedProperty(
    InheritableDecl& receiver, const PropDecl& member, const PropDecl& base)
{
    return MatchesInheritedProperty(receiver, member, base, receiver.DataTy());
}

bool GlobalVarChecker::MatchesOverrideInstance(
    InheritableDecl& receiver, Decl& member, Decl& base, DataTy baseInstance)
{
    if (&member == &base || !IsOverrideCandidate(base, member) || !member.GetTy().IsCorrect()) {
        return false;
    }
    if (auto baseFunc = DynamicCast<FuncDecl*>(&base)) {
        auto memberFunc = DynamicCast<FuncDecl*>(&member);
        return memberFunc && MatchesInheritedSignature(receiver, *memberFunc, *baseFunc, baseInstance);
    }
    if (auto baseProp = DynamicCast<PropDecl*>(&base)) {
        auto memberProp = DynamicCast<PropDecl*>(&member);
        return memberProp && MatchesInheritedProperty(receiver, *memberProp, *baseProp, baseInstance);
    }
    return true;
}

bool GlobalVarChecker::MatchesInheritedMember(InheritableDecl& receiver, Decl& member, Decl& base)
{
    if (&member == &base || !IsOverrideCandidate(base, member) || !member.GetTy().IsCorrect()) {
        return false;
    }
    if (base.IsFunc()) {
        return MatchesInheritedSignature(receiver, StaticCast<FuncDecl&>(member), StaticCast<FuncDecl&>(base));
    }
    return MatchesInheritedProperty(receiver, StaticCast<PropDecl&>(member), StaticCast<PropDecl&>(base));
}

bool GlobalVarChecker::MatchFirstInType(InheritableDecl& receiver, Ptr<InheritableDecl> type, Decl& base)
{
    if (!type) {
        return false;
    }
    for (auto member : type->GetMemberDeclPtrs()) {
        if (!MatchesInheritedMember(receiver, *member, base)) {
            continue;
        }
        AddOverride(receiver, base, *member);
        return true;
    }
    return false;
}

bool GlobalVarChecker::MatchInheritedMembersFirst(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base)
{
    // Start at the extended type for an extension, or at the superclass for a class.
    std::unordered_set<Ptr<InheritableDecl>> seen{&receiver};
    while (owner && seen.insert(owner).second) {
        if (MatchFirstInType(receiver, owner, base)) {
            return true;
        }
        // Extensions can provide members that implement an interface declared by another extension.
        for (auto extend : typeManager.GetDeclExtends(*owner)) {
            if (!extend || extend->TestAttr(Attribute::IMPORTED) || !seen.insert(extend).second) {
                continue;
            }
            if (MatchFirstInType(receiver, extend, base)) {
                return true;
            }
        }
        auto cls = DynamicCast<ClassDecl*>(owner);
        owner = cls ? cls->GetSuperClassDecl() : nullptr;
    }
    return false;
}

std::set<DataTy> GlobalVarChecker::GetMatchingInstances(
    InheritableDecl& receiver, Decl& member, Decl& base, const std::set<DataTy>& instances)
{
    std::set<DataTy> matched;
    for (auto& instance : instances) {
        if (MatchesOverrideInstance(receiver, member, base, instance)) {
            matched.insert(instance);
        }
    }
    return matched;
}

void GlobalVarChecker::MatchInstancesInType(InheritableDecl& receiver, Ptr<InheritableDecl> type, Decl& base,
    std::set<DataTy>& unresolved, bool& found)
{
    if (!type) {
        return;
    }
    for (auto member : type->GetMemberDeclPtrs()) {
        auto matched = GetMatchingInstances(receiver, *member, base, unresolved);
        if (matched.empty()) {
            continue;
        }
        AddOverrideForInstances(base, *member, matched);
        found = true;
        for (auto& instance : matched) {
            unresolved.erase(instance);
        }
        if (unresolved.empty()) {
            return;
        }
    }
}

void GlobalVarChecker::MatchInstancesInExtensions(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base,
    std::set<DataTy>& unresolved, bool& found, std::unordered_set<Ptr<InheritableDecl>>& seen)
{
    if (!owner) {
        return;
    }
    // Extensions can provide members that implement an interface declared by another extension.
    for (auto extend : typeManager.GetDeclExtends(*owner)) {
        if (!extend || extend->TestAttr(Attribute::IMPORTED) || !seen.insert(extend).second) {
            continue;
        }
        MatchInstancesInType(receiver, extend, base, unresolved, found);
        if (unresolved.empty()) {
            return;
        }
    }
}

void GlobalVarChecker::MatchInheritedInstances(InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base,
    std::set<DataTy>& unresolved, bool& found)
{
    std::unordered_set<Ptr<InheritableDecl>> seen{&receiver};
    while (owner && seen.insert(owner).second && !unresolved.empty()) {
        MatchInstancesInType(receiver, owner, base, unresolved, found);
        if (unresolved.empty()) {
            return;
        }
        MatchInstancesInExtensions(receiver, owner, base, unresolved, found, seen);
        auto cls = DynamicCast<ClassDecl*>(owner);
        owner = cls ? cls->GetSuperClassDecl() : nullptr;
    }
}

bool GlobalVarChecker::MatchInheritedMembers(
    InheritableDecl& receiver, Ptr<InheritableDecl> owner, Decl& base,
    const std::vector<Ptr<Decl>>& members, std::set<DataTy>& unresolved)
{
    if (!GetBaseInstances(receiver, base, unresolved)) {
        return MatchOverrides(receiver, base, members) || MatchInheritedMembersFirst(receiver, owner, base);
    }
    // A member declared on the receiver only resolves the instances it implements.
    bool found = false;
    MatchInstancesInType(receiver, &receiver, base, unresolved, found);
    MatchInheritedInstances(receiver, owner, base, unresolved, found);
    return unresolved.empty();
}

bool GlobalVarChecker::IsOverriddenDefault(
    InheritableDecl& receiver, Decl& member, const std::vector<Ptr<Decl>>& defaults)
{
    return std::any_of(defaults.begin(), defaults.end(), [&](auto other) {
        if (other->outerDecl == member.outerDecl || !MatchesInheritedMember(receiver, *other, member)) {
            return false;
        }
        auto owner = StaticCast<InterfaceDecl*>(other->outerDecl);
        auto ancestors = owner->GetAllSuperDecls();
        return std::find(ancestors.begin(), ancestors.end(), member.outerDecl) != ancestors.end();
    });
}

void GlobalVarChecker::CollectInterfaceDefaults(InheritableDecl& receiver, Decl& base, const ClassLikeDecl& super,
    const std::set<DataTy>* unresolved, std::vector<Ptr<Decl>>& defaults,
    std::unordered_map<Ptr<Decl>, std::set<DataTy>>& defaultInstances)
{
    for (auto member : super.GetMemberDeclPtrs()) {
        if (!member->TestAttr(Attribute::DEFAULT)) {
            continue;
        }
        if (!unresolved) {
            if (MatchesInheritedMember(receiver, *member, base)) {
                defaults.emplace_back(member);
            }
            continue;
        }
        auto matched = GetMatchingInstances(receiver, *member, base, *unresolved);
        if (matched.empty()) {
            continue;
        }
        defaults.emplace_back(member);
        defaultInstances.emplace(member, std::move(matched));
    }
}

void GlobalVarChecker::MatchInterfaceDefault(InheritableDecl& receiver, Decl& base,
    const std::vector<Ptr<ClassLikeDecl>>& supers, const std::set<DataTy>* unresolved)
{
    // Instance defaults are selected on the concrete receiver, not its abstract superclass.
    if (!base.TestAttr(Attribute::ABSTRACT) || (receiver.IsAbstractClass() && !base.TestAttr(Attribute::STATIC))) {
        return;
    }
    std::vector<Ptr<Decl>> defaults;
    std::unordered_map<Ptr<Decl>, std::set<DataTy>> defaultInstances;
    for (auto super : supers) {
        if (super == &receiver || super == base.outerDecl || !Is<InterfaceDecl>(super)) {
            continue;
        }
        CollectInterfaceDefaults(receiver, base, *super, unresolved, defaults, defaultInstances);
    }
    for (auto member : defaults) {
        if (IsOverriddenDefault(receiver, *member, defaults)) {
            continue;
        }
        if (!unresolved) {
            AddOverride(receiver, base, *member);
        } else {
            AddOverrideForInstances(base, *member, defaultInstances.at(member));
        }
    }
}

void GlobalVarChecker::CollectInterfaceImpl(
    InheritableDecl& receiver, Decl& base, const std::vector<Ptr<ClassLikeDecl>>& supers,
    const std::vector<Ptr<Decl>>& members)
{
    Ptr<InheritableDecl> owner;
    if (auto cls = DynamicCast<ClassDecl*>(&receiver)) {
        owner = cls->GetSuperClassDecl();
    } else if (auto ext = DynamicCast<ExtendDecl*>(&receiver); ext && ext->extendedType) {
        owner = Ty::GetDeclPtrOfTy<InheritableDecl>(ext->extendedType->GetTy());
    }
    // A matching implementation on the type or its superclass takes precedence over defaults.
    std::set<DataTy> unresolved;
    if (!MatchInheritedMembers(receiver, owner, base, members, unresolved)) {
        MatchInterfaceDefault(receiver, base, supers, unresolved.empty() ? nullptr : &unresolved);
    }
}

std::set<DataTy> GetDispatchOwnerInstances(const MemberAccess* access, const Decl& target, TypeManager& typeManager)
{
    if (!access || !access->baseExpr || !Is<ClassLikeDecl>(target.outerDecl) ||
        target.outerDecl->DataTy()->typeArgs.empty()) {
        return {};
    }
    auto receiver = access->baseExpr->DataTy();
    // Without a closed class or interface receiver, keep all candidates.
    if (!IsClosedType(receiver) || !receiver->IsClassLike()) {
        return {};
    }
    auto instances = Promotion(typeManager).Promote(receiver, target.outerDecl->DataTy());
    if (!std::all_of(instances.begin(), instances.end(), IsClosedType)) {
        return {};
    }
    return instances;
}

bool MayDispatchTo(const std::set<DataTy>& instances, const std::vector<DataTy>& candidateTypes, TypeManager& tm)
{
    if (instances.empty() || candidateTypes.empty()) {
        return true;
    }
    for (auto dispatchTy : instances) {
        if (std::any_of(candidateTypes.begin(), candidateTypes.end(),
            [&](auto candidateTy) { return !IsClosedType(candidateTy) || tm.IsTyEqual(dispatchTy, candidateTy); })) {
            return true;
        }
    }
    return false;
}

void GlobalVarChecker::CollectOverridingImpls(
    const Expr& expr, std::queue<Ptr<const Node>>& worklist, bool compound) const
{
    auto access = DynamicCast<const MemberAccess*>(&TypeCheckUtil::UnwrapParenExpr(expr));
    if (access && access->baseExpr) {
        auto base = DynamicCast<const RefExpr*>(&TypeCheckUtil::UnwrapParenExpr(*access->baseExpr));
        // A super access still visits its resolved member, but cannot dispatch to an override.
        if (base && base->isSuper) {
            return;
        }
    }
    auto target = expr.GetTarget();
    auto iter = overridingMembers.find(target);
    if (iter == overridingMembers.cend()) {
        return;
    }
    auto instances = GetDispatchOwnerInstances(access, *target, typeManager);
    for (const auto& candidate : iter->second) {
        if (!MayDispatchTo(instances, candidate.ownerInstances, typeManager)) {
            continue;
        }
        auto member = candidate.member;
        auto used = GetUsedMemberDecl(*member, !expr.TestAttr(Attribute::LEFT_VALUE));
        if (used && used->astKind == ASTKind::FUNC_DECL) {
            worklist.push(used);
        }
        if (compound && member->astKind == ASTKind::PROP_DECL) {
            if (auto getter = GetUsedMemberDecl(*member, true)) {
                worklist.push(getter);
            }
        }
    }
}

void GlobalVarChecker::CollectInRefExpr(const RefExpr& re)
{
    if (re.ref.target == nullptr || re.ref.target->astKind == ASTKind::GENERIC_PARAM_DECL || re.isThis ||
        re.ref.target->TestAttr(Attribute::IMPORTED) || IsExternalForeign(*re.ref.target) ||
        re.ref.target->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
        return;
    }
    // If referring a global or static variable, add it in the graph.
    if (IsRefGlobalOrStaticVar(re)) {
        auto targetVarDecl = StaticAs<ASTKind::VAR_DECL>(re.ref.target);
        CJC_ASSERT(targetVarDecl);
        graph.AddEdge(currentNode->var, *targetVarDecl, re);
    }
    return;
}

void GlobalVarChecker::CollectInMemberAccessExpr(const MemberAccess& ma)
{
    if (!ma.target) {
        return;
    }
    // If referring a global or static variable via a member access,
    // e.g., SomeClass.some_static_variable,
    // add it in the graph.
    if (IsGlobalOrStaticOrConstVar(*ma.target)) {
        auto varDecl = StaticAs<ASTKind::VAR_DECL>(ma.target);
        CJC_ASSERT(varDecl);
        graph.AddEdge(currentNode->var, *varDecl, ma);
    }
    return;
}

/**
 * @Return value:
 *   true -> Checking success
 *   false -> Checking failure and detecting issues
 */
bool GlobalVarChecker::CheckInSameFile() const
{
    bool result = true;
    for (auto& it : graph.nodes) {
        auto& defNode = it.second;
        if (!CheckVarUsageForDefNode(*defNode)) {
            result = false;
        }
    }
    return result;
}

/**
 * @Return value:
 *   true -> Checking success
 *   false -> The variable wrapped in the `defNode` uses an uninitialized variable,
 *            and these two variables are in the same file.
 */
bool GlobalVarChecker::CheckVarUsageForDefNode(const DefNode& defNode) const
{
    for (auto usage : defNode.usage) {
        auto& usedNode = usage.node;
        if (!IsInSameFile(defNode.var, usedNode.var)) {
            continue;
        }
        if (usedNode.visitOrder >= defNode.visitOrder) {
            std::string identifierPrefix = (defNode.var.astKind == ASTKind::FUNC_DECL && defNode.var.outerDecl)
                ? (defNode.var.outerDecl->identifier.Val() + ".")
                : "";
            std::string identifier = (defNode.var.astKind != ASTKind::VAR_WITH_PATTERN_DECL)
                ? (identifierPrefix + defNode.var.identifier.Val())
                : usage.refNode.GetTarget()->identifier.Val();
            diag.Diagnose(usage.refNode, usage.refPos, DiagKind::sema_global_var_used_before_initialization,
                usage.refName, identifier);
            return false;
        }
    }
    return true;
}

/**
 * Though we can reorder the initialization order of global variables from different files,
 * we must obey that variables in a same file are initialized in their definition order.
 * Thus, we add a fake def-use edge between variables in the same file.
 * ```
 * let g = bar()
 * let h = baz()
 * let u = baz()
 * ```
 * We add fake def-use edges: h <- g, u <- g, u <- h;
 * thus, we ensure that `g` will be initialized first; then, `h` and `u` are initialized.
 */
void GlobalVarChecker::CheckCrossFile(const Package& package)
{
    for (auto& file : package.files) {
        if (file == nullptr) {
            continue;
        }
        AddInitializationOrderEdge(*file);
    }
    CheckByToposort();
}

void GlobalVarChecker::AddInitializationOrderEdge(const File& file)
{
    Ptr<VarDecl> prevDecl = nullptr;
    for (auto& decl : file.decls) {
        if (decl && decl->astKind == ASTKind::VAR_DECL) {
            auto* varDecl = StaticAs<ASTKind::VAR_DECL>(decl.get());
            if (prevDecl) {
                // A fake def-use edge: current variable uses previous defined variable.
                graph.AddEdge(*varDecl, *prevDecl);
            }
            prevDecl = varDecl;
        }
    }
}

void GlobalVarChecker::CheckByToposort()
{
    for (auto& it : graph.nodes) {
        auto& defNode = it.second;
        if (defNode->color == Color::WHITE) {
            // If a cycle is detected, early return.
            if (!ToposortDFS(*defNode)) {
                return;
            }
        }
    }
}

/**
 * @Return value:
 *   true -> toposort success
 *   false -> a cycle detected
 */
bool GlobalVarChecker::ToposortDFS(DefNode& node)
{
    if (node.color == Color::BLACK) {
        return true;
    }
    // Detect a cycle
    if (node.color == Color::GRAY) {
        return false;
    }
    node.color = Color::GRAY;
    for (auto& usage : node.usage) {
        if (!ToposortDFS(usage.node)) {
            if (usage.node.color == Color::GRAY) {
                diag.Diagnose(usage.refNode, usage.refPos, DiagKind::sema_used_before_initialization, usage.refName);
            }
            // Also set black for early quit. Used to distinguish the situation from detecting cycle.
            node.color = Color::BLACK;
            return false;
        }
    }
    node.color = Color::BLACK;
    return true;
}

void GlobalVarChecker::DoCheck(const Package& package)
{
    bool result = CheckInSameFile();
    // If checking in the same file fails, there is no need to check cross files.
    if (!result) {
        return;
    }
    CheckCrossFile(package);
}
} // namespace

void TypeChecker::TypeCheckerImpl::CheckGlobalVarInitialization([[maybe_unused]]ASTContext& ctx, const Package& package)
{
    GlobalVarChecker checker(diag, typeManager);
    checker.CollectOverridingMembers(package);
    checker.DoCollect(package);
    checker.DoCheck(package);
}
} // namespace Cangjie
