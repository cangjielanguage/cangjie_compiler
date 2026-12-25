// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "TypeCheckerImpl.h"

#include "DiagSuppressor.h"
#include "Diags.h"
#include "JoinAndMeet.h"
#include "TypeCheckUtil.h"
#include "ExtraScopes.h"
#include "cangjie/AST/ModalInfo.h"

#include "cangjie/Frontend/CompilerInstance.h"

using namespace Cangjie;
using namespace AST;
using namespace Sema;
using namespace TypeCheckUtil;
using namespace Utils;

namespace {
// Preserve pending literals during generic argument inference, but not when synthesizing
// an argument whose target provides no lambda return type.
class FuncArgLambdaBodyGuard {
public:
    FuncArgLambdaBodyGuard(ASTContext& ctx, bool isGenericArgument, bool deferLiterals)
        : ctx(ctx), saved(ctx.inFuncArgLambdaBody)
    {
        if (!deferLiterals) {
            ctx.inFuncArgLambdaBody = 0;
        } else if (isGenericArgument) {
            ++ctx.inFuncArgLambdaBody;
        }
    }
    ~FuncArgLambdaBodyGuard()
    {
        ctx.inFuncArgLambdaBody = saved;
    }
    FuncArgLambdaBodyGuard(const FuncArgLambdaBodyGuard&) = delete;
    FuncArgLambdaBodyGuard& operator=(const FuncArgLambdaBodyGuard&) = delete;

private:
    ASTContext& ctx;
    size_t saved;
};

// we should clear the nodes in the block and then recheck the body according to the new `target`.
void ClearLambdaBodyForReCheck(const LambdaExpr& le)
{
    Walker(le.funcBody->body.get(), [](Ptr<Node> node) {
        if (Is<Type>(node) || Is<Generic>(node)) {
            // In the `PreCheck` stage:
            // The `Ty` of `Type` was set by `GetTyFromASTType`.
            // The `Ty` of `GenericParamDecl` was set by `SetDeclTy`.
            return VisitAction::SKIP_CHILDREN;
        } else if (Is<FuncParam>(node) && node->TestAttr(AST::Attribute::HAS_INITIAL)) {
            // Keep the parameter itself, as clearing it drops the `HAS_INITIAL` marker needed by the call check.
            // Its default value and desugar function may use the lambda parameter, so they are re-checked.
            return VisitAction::WALK_CHILDREN;
        } else {
            node->Clear();
            return VisitAction::WALK_CHILDREN;
        }
    }).Walk();
}

bool IsAnyParamTypeOmitted(const LambdaExpr& le)
{
    CJC_ASSERT(le.funcBody && !le.funcBody->paramLists.empty());
    auto& paramList = le.funcBody->paramLists[0];
    return std::any_of(paramList->params.cbegin(), paramList->params.cend(), [](auto& param) {
        return param->type == nullptr;
    });
}

// Collect the VarDecl identifiers from a pattern subtree, e.g. x and y from a destructuring
// declaration's irrefutablePattern (`let (x, y) = (p, q)`), v from an if-let's patterns
// (`if (let Some(v) <- Some(p))`), or i from a for-in's pattern (`for (i in [p])`). Caller
// inserts them into aliases after the node is fully checked, so the scope starts correctly.
std::vector<std::string> CollectPatternAliasNames(Ptr<const Node> patternRoot)
{
    std::vector<std::string> names;
    if (!patternRoot) {
        return names;
    }
    // Collect VarDecl identifiers by walking the pattern subtree.  The Walker visits the whole
    // pattern tree on its own (including nested EnumPattern / VarPattern sub-patterns), so
    // collecting inline must not recurse manually or the per-nesting-level walkers make the cost
    // exponential.  A VAR_OR_ENUM_PATTERN that has not been desugared keeps its identifier
    // directly; a VarPattern's varDecl is reached via the Walker and caught by the VarDecl
    // branch.
    ConstWalker(patternRoot, [&names](Ptr<const Node> pat) -> VisitAction {
        if (auto vd = DynamicCast<VarDecl*>(pat)) {
            names.push_back(vd->identifier);
        } else if (auto vep = DynamicCast<VarOrEnumPattern*>(pat)) {
            names.push_back(vep->identifier);
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
    return names;
}

// On a RefExpr to an aliased parameter, walk up the ancestor chain and remove the stale
// type-check cache from each ancestor not already cleared.
void ClearAncestorCache(ASTContext& ctx, const std::vector<Ptr<const Node>>& parentStack,
                        std::unordered_set<Ptr<const Node>>& clearedNodes)
{
    for (size_t i = parentStack.size(); i > 0; i--) {
        auto p = parentStack[i - 1];
        if (clearedNodes.count(p) > 0) {
            break;
        }
        ctx.RemoveTypeCheckCache(*p);
        clearedNodes.insert(p);
    }
}

// The scope a newly registered alias lives in. Only an if-let / while-let binding
// (LetPatternDestructor) needs the enclosing IfExpr / WhileExpr as its scope: in a compound
// condition (`if (let A(v) <- E.A(p) && cond)` or a parenthesized condition) its syntactic
// parent is a BinaryExpr / ParenExpr whose post-action fires before the body is walked, which
// would erase the alias too early. Other declarations bind in their syntactic parent (the
// enclosing block), and climbing for them would cross a nested lambda boundary and erase an
// outer parameter's own alias entry after the shadowName restore point.
Ptr<const Node> GetAliasScope(Ptr<const Node> decl, const std::vector<Ptr<const Node>>& parentStack)
{
    if (!DynamicCast<LetPatternDestructor*>(decl)) {
        return parentStack.back();
    }
    for (auto it = parentStack.rbegin(); it != parentStack.rend(); ++it) {
        if (auto ie = DynamicCast<IfExpr*>(*it)) {
            return ie;
        }
        if (auto we = DynamicCast<WhileExpr*>(*it)) {
            return we;
        }
    }
    return parentStack.back();
}

// A cleared VarDecl / VarWithPatternDecl / LetPatternDestructor means its initializer used an
// alias. Once the initializer is fully checked, the declared variable (for VarDecl) or the names
// bound in the destructuring pattern (for VarWithPatternDecl / LetPatternDestructor) become
// aliases themselves. Register them with the enclosing scope so they are removed again when that
// scope is exited.
void RegisterNewAliases(Ptr<const Node> decl, Ptr<const Node> scope,
                        std::unordered_set<std::string>& aliases,
                        std::unordered_map<Ptr<const Node>, std::vector<std::string>>& aliasDecl)
{
    std::vector<std::string> newAliases;
    if (auto vpd = DynamicCast<VarWithPatternDecl*>(decl)) {
        newAliases = CollectPatternAliasNames(vpd->irrefutablePattern.get());
    } else if (auto varDecl = DynamicCast<VarDecl*>(decl)) {
        newAliases.push_back(varDecl->identifier);
    } else if (auto lpd = DynamicCast<LetPatternDestructor*>(decl)) {
        for (auto& p : lpd->patterns) {
            auto names = CollectPatternAliasNames(p.get());
            newAliases.insert(newAliases.end(), names.begin(), names.end());
        }
    }
    // Only register names that are not aliases yet. Inserting an existing name is a no-op, but
    // pushing it to aliasDecl anyway would make the scope-exit erase below remove the pre-existing
    // alias itself (e.g. a destructured name shadowing a lambda parameter), turning valid code
    // into a false mismatch on later candidates.
    for (auto& name : newAliases) {
        if (aliases.insert(name).second) {
            aliasDecl[scope].push_back(name);
        }
    }
}

// A for-in's bound names get their types from the in-expression's element type, so when the
// in-expression references an aliased parameter (e.g. `for (i in [p])`), the bound names become
// aliases too and must be registered before the body is walked. The ForInExpr's post-action is
// too late for that: the body is a child of the ForInExpr and is walked before it. Idempotent --
// names already registered are no-ops thanks to the insert-result guard in RegisterNewAliases.
void RegisterForInAliases(const std::vector<Ptr<const Node>>& parentStack,
                          std::unordered_set<std::string>& aliases,
                          std::unordered_map<Ptr<const Node>, std::vector<std::string>>& aliasDecl)
{
    for (auto it = parentStack.rbegin(); it != parentStack.rend(); ++it) {
        auto fie = DynamicCast<ForInExpr*>(*it);
        if (!fie) {
            continue;
        }
        for (auto& name : CollectPatternAliasNames(fie->pattern.get())) {
            if (aliases.insert(name).second) {
                aliasDecl[fie].push_back(name);
            }
        }
    }
}

void ClearCacheForNames(ASTContext& ctx, const LambdaExpr& le, const std::vector<std::string>& paramNames)
{
    std::vector<Ptr<const Node>> parentStack;
    std::unordered_set<Ptr<const Node>> clearedNodes;
    std::unordered_set<std::string> aliases(paramNames.cbegin(), paramNames.cend()); // potential aliases of parameters
    std::unordered_map<Ptr<const Node>, std::vector<std::string>> aliasDecl;
    std::unordered_map<Ptr<const Node>, std::vector<std::string>> aliasShadow; // a simplistic version of symbol table
    auto shadowName = [&aliases, &aliasShadow](const LambdaExpr& le) {
        CJC_ASSERT(le.funcBody && !le.funcBody->paramLists.empty());
        for (auto& param : le.funcBody->paramLists[0]->params) {
            CJC_NULLPTR_CHECK(param);
            auto id = param->identifier;
            if (aliases.count(id) > 0) {
                aliasShadow[&le].push_back(id);
                aliases.erase(id);
            }
        }
    };
    auto preAction = [&ctx, &aliases, &aliasDecl, &clearedNodes, &parentStack, &shadowName](
                         Ptr<Node> node) -> VisitAction {
        parentStack.push_back(node);
        if (auto re = DynamicCast<RefExpr*>(node); re && aliases.count(re->ref.identifier) > 0) {
            ClearAncestorCache(ctx, parentStack, clearedNodes);
            // Register for-in bound names before their body is walked: the ForInExpr's
            // post-action fires after the whole body, too late to clear the body's stale caches.
            RegisterForInAliases(parentStack, aliases, aliasDecl);
        } else if (auto lam = DynamicCast<LambdaExpr*>(node)) {
            shadowName(*lam); // shadow by local var is too complicated to track. skip here
        }
        return aliases.empty() ? VisitAction::SKIP_CHILDREN : VisitAction::WALK_CHILDREN;
    };
    auto postAction = [&aliases, &aliasDecl, &aliasShadow, &parentStack, &clearedNodes](
                          Ptr<const Node> /* node */) -> VisitAction {
        auto top = parentStack.back();
        parentStack.pop_back();
        if (clearedNodes.count(top) > 0) {
            // The root block is always cleared once any aliased RefExpr is hit (ClearAncestorCache
            // walks to the bottom of the stack); at that point parentStack is already empty, and
            // there is no enclosing scope to register the root's bindings into.
            if (!parentStack.empty()) {
                RegisterNewAliases(top, GetAliasScope(top, parentStack), aliases, aliasDecl);
            }
        }
        for (auto name : aliasShadow[top]) {
            aliases.insert(name);
        }
        for (auto name : aliasDecl[top]) {
            aliases.erase(name);
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(le.funcBody->body.get(), preAction, postAction).Walk();
}

void ClearInvalidTypeCheckCache(ASTContext& ctx, const LambdaExpr& le, const ModalTy target)
{
    if ((ctx.lastTargetTypeMap.count(&le) == 0 || ctx.lastTargetTypeMap[&le] != target) && IsAnyParamTypeOmitted(le)) {
        std::vector<std::string> names;
        CJC_ASSERT(le.funcBody && !le.funcBody->paramLists.empty());
        for (auto& param : le.funcBody->paramLists[0]->params) {
            CJC_NULLPTR_CHECK(param);
            if (!param->type) {
                names.push_back(param->identifier);
            }
        }
        ClearCacheForNames(ctx, le, names);
    }
}

// return: true if error, false if no error
bool DiagInferParamTyFail(DiagnosticEngine& diag, LambdaExpr& le)
{
    for (auto& node : le.funcBody->paramLists[0]->params) {
        if (!node->type) {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_lambdaExpr_must_have_type_annotation, *node);
            le.SetTy({TypeManager::GetInvalidTy()});
            return true;
        }
    }
    return false;
}

// a member usage on a lambda param: the param's id, the member's sig and possible type decls
struct ParamMemUsage {
    std::string id;
    MemSig sig;
    std::set<Ptr<Decl>> decls;
    bool resultConstrained = false;
};

// if it's a member func call to a param, return the param's id, the member sig and possible type decls
// otherwise return empty string and empty set
ParamMemUsage FindCandidatesFromCall(ASTContext& ctx, const CallExpr& ce,
    const std::map<std::string, Ptr<FuncParam>>& unsolvedParams, bool resultConstrained)
{
    auto ma = DynamicCast<MemberAccess*>(ce.baseFunc.get());
    auto re = ma ? DynamicCast<RefExpr*>(ma->baseExpr.get()) : nullptr;
    if (!re || unsolvedParams.count(re->ref.identifier) == 0) {
        return {"", {}, {}};
    }
    auto id = re->ref.identifier;
    auto sig = MemSig{ma->field, false, ce.args.size(), ma->typeArguments.size()};
    return {id, sig, ctx.Mem2Decls(sig), resultConstrained};
}

// if it's a member access to a param, return the param's id, the member sig and possible type decls
// otherwise return empty string and empty set
ParamMemUsage FindCandidatesFromAccess(ASTContext& ctx, MemberAccess& ma,
    const std::map<std::string, Ptr<FuncParam>>& unsolvedParams, bool resultConstrained)
{
    if (auto re = DynamicCast<RefExpr*>(ma.baseExpr.get())) {
        if (unsolvedParams.count(re->ref.identifier) > 0) {
            auto id = re->ref.identifier;
            auto sig = MemSig{ma.field, true};
            return {id, sig, ctx.Mem2Decls(sig), resultConstrained};
        }
    }
    return {"", {}, {}};
}

ParamMemUsage FindCandidatesFromSubscript(ASTContext& ctx, SubscriptExpr& se,
    const std::map<std::string, Ptr<FuncParam>>& unsolvedParams, bool resultConstrained)
{
    if (auto re = DynamicCast<RefExpr*>(se.baseExpr.get())) {
        if (unsolvedParams.count(re->ref.identifier) > 0) {
            auto id = re->ref.identifier;
            auto sig = MemSig{"[]", false, se.indexExprs.size(), 0};
            return {id, sig, ctx.Mem2Decls(sig), resultConstrained};
        }
    }
    return {"", {}, {}};
}

FuncBody* GetFuncLikeFuncBody(Node& funcLike)
{
    if (auto fd = DynamicCast<FuncDecl>(&funcLike)) {
        return fd->funcBody.get();
    }
    if (auto le = DynamicCast<LambdaExpr>(&funcLike)) {
        return le->funcBody.get();
    }
    return nullptr;
}

std::string GetRefCaptureName(const NameReferenceExpr& nre)
{
    if (auto ma = DynamicCast<MemberAccess>(&nre)) {
        if (ma->baseExpr && IsThisOrSuper(*ma->baseExpr)) {
            return "this";
        }
        return ma->field.Val();
    }
    if (auto re = DynamicCast<RefExpr>(&nre)) {
        if (re->isThis || re->isSuper) {
            return "this";
        }
        if (auto target = re->GetTarget()) {
            return target->identifier.Val();
        }
    }
    return "";
}

bool IsImplicitThisMemberRef(const ASTContext& ctx, const RefExpr& re)
{
    if (re.isThis || re.isSuper) {
        return false;
    }
    auto target = re.GetTarget();
    if (!target || !target->IsMemberDecl() || target->TestAnyAttr(Attribute::STATIC, Attribute::GLOBAL)) {
        return false;
    }
    return GetCurThisModal(ctx, re.scopeName).local != Mode::NOT;
}

/// Walk outer-scope refs in \p funcLike that requires local capture checking.
/// for lambda with target type, capture @local? in non @local? lambda is error; for lambda without target type, this
/// causes the lambda to be inferred @local? mode.
template <typename Fn>
void WalkFuncLikeLocalCaptureRefs(const ASTContext& ctx, const Node& funcLike, Block* body, Fn&& visit)
{
    Walker(body, [&ctx, &funcLike, &visit](Ptr<Node> node) {
        if (node->astKind == ASTKind::LAMBDA_EXPR || node->astKind == ASTKind::FUNC_DECL) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto re = DynamicCast<RefExpr>(node)) {
            if (re->isThis || re->isSuper) {
                visit(*re);
                return VisitAction::SKIP_CHILDREN;
            }
            if (IsImplicitThisMemberRef(ctx, *re)) {
                visit(*re);
                return VisitAction::SKIP_CHILDREN;
            }
            if (auto target = re->GetTarget(); target && (Is<VarDecl>(target) || Is<FuncDecl>(target)) &&
                !target->TestAnyAttr(Attribute::STATIC, Attribute::GLOBAL) && !target->IsMemberDecl()) {
                auto targetDefSite = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, target->scopeName);
                if (!targetDefSite || !targetDefSite->node || targetDefSite->node == &funcLike) {
                    return VisitAction::WALK_CHILDREN;
                }
                visit(*re);
            }
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
}

// Re-apply the concrete modal recorded during inference to the instantiated lambda param type.
// TypeSubst stores only DataTy, so the instantiated modal is the placeholder's own (IDEAL); the
// concrete modal (e.g. the @local! formal) lives in the constraint set's lower bounds. Any modal
// still IDEAL (never constrained) defaults to ~local per spec: "If a mode cannot be inferred from
// context, then it defaults to ~local."
ModalTy ApplyLamParamModal(TypeManager& tyMgr, ModalTy instTy, ModalTy paramTy)
{
    if (auto tv = DynamicCast<GenericsTy*>(paramTy.Ty().get())) {
        auto it = tyMgr.constraints.find(tv);
        if (it != tyMgr.constraints.end() && !it->second.lbs.empty()) {
            auto lbModal = JoinAndMeet::JoinMode(tyMgr, it->second.lbs.raw());
            if (lbModal.local != Mode::IDEAL && lbModal.local != Mode::NOT) {
                return instTy.With(lbModal);
            }
        }
    }
    return instTy;
}
} // namespace

void TypeChecker::TypeCheckerImpl::ResetLambdaForReinfer(ASTContext& ctx, const AST::LambdaExpr& le)
{
    le.funcBody->retType.reset(nullptr);
    AddRetTypeNode(*le.funcBody);
    le.funcBody->Clear();
    Walker(le.funcBody->body.get(), [](Ptr<Node> node) {
        // The type of a generic parameter is built in PreCheck and is not rebuilt when the body is
        // re-checked here, while calls to a local generic declaration in the body still read it
        // (e.g. FillTypeArgumentsTy). Clearing it leaves an initial type that fails the cast to
        // GenericsTy.
        if (Is<GenericParamDecl>(node)) {
            return VisitAction::SKIP_CHILDREN;
        }
        // The desugar function of a default parameter and its HAS_INITIAL marker are built by
        // AddDefaultFunction in PrepareTypeCheck and are not rebuilt when the body is re-checked
        // here, and FuncParam::Clear() would drop HAS_INITIAL, which the call check needs to fill
        // the default argument. Keep the parameter itself, but still clear its default value and
        // desugar function, as they may reference the lambda parameter being re-inferred.
        if (Is<FuncParam>(node) && node->TestAttr(AST::Attribute::HAS_INITIAL)) {
            return VisitAction::WALK_CHILDREN;
        }
        if ((Is<Decl>(node) || Is<Expr>(node)) && !Ty::IsInitialTy(node->DataTy())) {
            node->Clear();
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
    ctx.ClearTypeCheckCache(*le.funcBody);
}

bool TypeChecker::TypeCheckerImpl::SolveLamExprParamTys(ASTContext& ctx, AST::LambdaExpr& le)
{
    auto tyVars = typeManager.GetInnermostUnsolvedTyVars();
    auto sol = SolveConstraints(typeManager.constraints);
    bool successful = false;
    if (sol && !HasUnsolvedTyVars(*sol, tyVars)) {
        ResetLambdaForReinfer(ctx, le);
        for (auto& node : le.funcBody->paramLists[0]->params) {
            auto instTy = typeManager.GetInstantiatedTy(node->GetTy(), *sol);
            // TypeSubst stores only DataTy, so the instantiated modal is the placeholder's
            // own (IDEAL). The concrete modal recorded during inference (e.g. foo's @local!
            // formal) lives in the constraint set's lower bounds; re-apply it here. Any
            // modal still IDEAL (never constrained) defaults to ~local per spec: "If a
            // mode cannot be inferred from context, then it defaults to ~local."
            instTy = ApplyLamParamModal(typeManager, instTy, node->GetTy());
            node->SetTy(typeManager.ReplaceIdealTy(instTy));
        }
        // The instantiated parameter types are tentative until the body checks successfully.
        DiagSuppressor ds(diag);
        if (Synthesize({ctx, SynPos::EXPR_ARG}, le.funcBody.get()).IsCorrect() && le.funcBody->body &&
            le.funcBody->body->GetTy().IsCorrect()) {
            le.SetTy(le.funcBody->GetTy());
            successful = true;
        }
        if (successful || !IsAnyParamTypeOmitted(le)) {
            ds.ReportDiag();
        }
    }
    if (!successful && DiagInferParamTyFail(diag, le)) {
        return false;
    }
    return true;
}

void TypeChecker::TypeCheckerImpl::TryInferFromSyntaxInfo(ASTContext& ctx, const AST::LambdaExpr& le)
{
    if (typeManager.GetInnermostUnsolvedTyVars().empty()) {
        return;
    }
    std::map<std::string, Ptr<FuncParam>> unsolvedParams;
    std::map<std::string, std::set<Ptr<Decl>>> candidates;
    std::map<std::string, std::vector<MemSig>> memSigs;
    std::map<std::string, MemSigSet> resultConstrainedMemSigs;
    for (auto& param : le.funcBody->paramLists[0]->params) {
        if (param->GetTy()->IsPlaceholder()) {
            unsolvedParams[param->identifier] = param;
        }
    }
    if (unsolvedParams.empty()) {
        return;
    }

    auto candiHandler = [&candidates, &memSigs, &resultConstrainedMemSigs](const ParamMemUsage& candi) {
        if (candi.id.empty()) {
            return false;
        }
        memSigs[candi.id].push_back(candi.sig);
        if (candi.resultConstrained) {
            resultConstrainedMemSigs[candi.id].insert(candi.sig);
        }
        if (candidates.count(candi.id) == 0) {
            candidates[candi.id] = candi.decls;
        } else {
            EraseIf(candidates[candi.id], [&candi](Ptr<Decl> d) { return candi.decls.count(d) == 0; });
        }
        return true;
    };
    bool resultConstrained = false;
    std::function<VisitAction(Ptr<Node>)> memberScanner;
    memberScanner = [&ctx, &unsolvedParams, &candiHandler, &memberScanner, &resultConstrained](
        Ptr<Node> n) -> VisitAction {
        if (auto be = DynamicCast<BinaryExpr*>(n)) {
            auto old = resultConstrained;
            resultConstrained = true;
            Walker(be->leftExpr.get(), memberScanner).Walk();
            Walker(be->rightExpr.get(), memberScanner).Walk();
            resultConstrained = old;
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto ie = DynamicCast<IsExpr*>(n)) {
            auto old = resultConstrained;
            resultConstrained = true;
            Walker(ie->leftExpr.get(), memberScanner).Walk();
            resultConstrained = old;
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto ae = DynamicCast<AsExpr*>(n)) {
            auto old = resultConstrained;
            resultConstrained = true;
            Walker(ae->leftExpr.get(), memberScanner).Walk();
            resultConstrained = old;
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto ce = DynamicCast<CallExpr*>(n)) {
            if (candiHandler(FindCandidatesFromCall(ctx, *ce, unsolvedParams, resultConstrained))) {
                // need to skip baseFunc to avoid handling it again as an access to var/prop
                for (auto& arg : ce->args) {
                    Walker(arg.get(), memberScanner).Walk();
                }
                return VisitAction::SKIP_CHILDREN;
            }
        } else if (auto se = DynamicCast<SubscriptExpr*>(n)) {
            if (candiHandler(FindCandidatesFromSubscript(ctx, *se, unsolvedParams, resultConstrained))) {
                for (auto& index : se->indexExprs) {
                    Walker(index.get(), memberScanner).Walk();
                }
                return VisitAction::SKIP_CHILDREN;
            }
        } else if (auto ma = DynamicCast<MemberAccess*>(n)) {
            candiHandler(FindCandidatesFromAccess(ctx, *ma, unsolvedParams, resultConstrained));
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(le.funcBody.get(), memberScanner).Walk();

    for (auto& [id, decls] : candidates) {
        TryEnforceCandidate(*StaticCast<TyVar>(unsolvedParams[id]->DataTy()), decls, typeManager, memSigs[id],
            resultConstrainedMemSigs[id]);
    }
}

ModalTy TypeChecker::TypeCheckerImpl::SynLamExpr(ASTContext& ctx, LambdaExpr& le, bool deferLiterals)
{
    if (le.funcBody == nullptr || le.funcBody->paramLists.empty()) {
        return {TypeManager::GetInvalidTy()};
    }
    // Lambda's return type is added by compiler, so reset it here to allow re-checking.
    le.funcBody->retType.reset(nullptr);
    AddRetTypeNode(*le.funcBody);
    le.funcBody->retType->begin = le.begin;
    le.funcBody->retType->end = le.end;
    CJC_ASSERT(le.funcBody && !le.funcBody->paramLists.empty());
    TyVarScope sc(typeManager, &le);
    // While synthesizing the body of a lambda that is a direct argument of a generic call,
    // expressions carrying the lambda's contextual return type keep their ideal literal types
    // pending so generic type argument inference can unify them against the expected type.
    FuncArgLambdaBodyGuard bodyGuard(ctx, ctx.funcArgReachable.count(&le) > 0, deferLiterals);
    for (auto& node : le.funcBody->paramLists[0]->params) {
        CJC_NULLPTR_CHECK(node);
        ModalTy ty = Synthesize({ctx, SynPos::NONE}, node->type.get());
        if (Ty::IsTyCorrect(ty)) {
            node->SetTy(ty);
        } else if (ctx.funcArgReachable.count(&le) == 0 && !node->type) {
            // The unannotated lambda parameter's modal starts as IDEAL (pending, awaiting
            // inference): it unifies with any concrete formal modal and is defaulted back to
            // ~local by ReplaceIdealTy if inference never constrains it.
            node->SetTy({typeManager.AllocTyVar("T-Lam", true), Mode::IDEAL});
        } else {
            diag.DiagnoseRefactor(DiagKindRefactor::sema_lambdaExpr_must_have_type_annotation, *node);
            le.SetTy({TypeManager::GetInvalidTy()});
            return le.GetTy();
        }
    }
    TryInferFromSyntaxInfo(ctx, le);
    bool skipSolving = typeManager.GetInnermostUnsolvedTyVars().empty();
    ModalTy leTy{};
    {
        DiagSuppressor ds(diag);
        leTy = Synthesize({ctx, SynPos::EXPR_ARG}, le.funcBody.get());
        if (skipSolving) {
            ds.ReportDiag();
        }
    }
    // `funcBody` containing invalid expressions can have valid types.
    // We have to use `funcBody->body` to determine if there are errors.
    if (!Ty::IsTyCorrect(leTy) || !le.funcBody->body || !le.funcBody->body->GetTy().IsCorrect()) {
        le.SetTy({TypeManager::GetInvalidTy()});
        if (DiagInferParamTyFail(diag, le)) {
            return le.GetTy();
        }
    } else {
        if (skipSolving) {
            le.SetTy(le.funcBody->GetTy());
        } else {
            if (!SolveLamExprParamTys(ctx, le)) {
                return le.GetTy();
            }
        }
    }
    if (auto ft = DynamicCast<FuncTy*>(le.DataTy())) {
        le.funcBody->retType->SetTy(ft->retTy);
    } else {
        le.funcBody->retType->SetTy({TypeManager::GetInvalidTy()});
    }
    if (le.GetTy().IsCorrect()) {
        InferLamExprModal(ctx, le);
        CheckLocalCaptures(ctx, le);
    }
    return le.GetTy();
}

void TypeChecker::TypeCheckerImpl::DiagInvalidLocalFuncType(const Node& le)
{
    diag.DiagnoseRefactor(DiagKindRefactor::sema_invalid_local_func_type, le,
        le.astKind == ASTKind::LAMBDA_EXPR ? "lambda" : "local function");
}

bool TypeChecker::TypeCheckerImpl::CheckLocalCapture(
    const ASTContext& ctx, const Node& func, const RefExpr& expr) const
{
    auto funcLocal = func.TyMode().local;
    auto receiver = GetReceiverTy(ctx, expr);
    auto varMode = receiver.Mode();
    if (typeManager.IsCopyType(receiver.Ty())) {
        return true;
    }
    if (funcLocal == Mode::NOT && varMode.local == Mode::NOT) {
        return true;
    }
    if (funcLocal == Mode::HALF && varMode.local != Mode::FULL) {
        return true;
    }
    diag.DiagnoseRefactor(DiagKindRefactor::sema_bad_capture_local, expr,
        varMode.LocalString(), GetRefCaptureName(expr), func.TyMode().LocalString(),
        func.astKind == ASTKind::FUNC_DECL ? "function" : "lambda");
    return false;
}

void TypeChecker::TypeCheckerImpl::CheckLocalCaptures(const ASTContext& ctx, Node& funcLike)
{
    if (!funcLike.GetTy().IsCorrect()) {
        return;
    }
    auto body = GetFuncLikeFuncBody(funcLike);
    if (!body || !body->body) {
        return;
    }
    bool ok = true;
    WalkFuncLikeLocalCaptureRefs(ctx, funcLike, &*body->body, [this, &ctx, &funcLike, &ok](const RefExpr& re) {
        ok = CheckLocalCapture(ctx, funcLike, re) && ok;
    });
    if (!ok) {
        funcLike.SetTy({TypeManager::GetInvalidTy()});
        if (auto fb = GetFuncLikeFuncBody(funcLike)) {
            fb->SetTy({TypeManager::GetInvalidTy()});
        }
    }
}

// @local? if captures a @local? var; otherwise @~local.
void TypeChecker::TypeCheckerImpl::InferLamExprModal(ASTContext& ctx, LambdaExpr& le)
{
    if (!le.funcBody || !le.funcBody->body || !le.GetTy().IsCorrect()) {
        return;
    }

    // capture @local! is error, so ignored here.
    bool capturesLocalHalf = false;
    WalkFuncLikeLocalCaptureRefs(
        ctx, le, le.funcBody->body.get(), [this, &ctx, &capturesLocalHalf](const RefExpr& re) {
            auto receiver = GetReceiverTy(ctx, re);
            if (receiver.Mode().local == Mode::HALF && !typeManager.IsCopyType(receiver.Ty())) {
                capturesLocalHalf = true;
            }
        });

    if (capturesLocalHalf) {
        le.SetTy(le.GetTy().With(Mode::HALF));
        le.funcBody->SetTy(le.funcBody->GetTy().With(Mode::HALF));
    }
}

ModalTy TypeChecker::TypeCheckerImpl::SynthesizeWithoutLambdaReturnContext(ASTContext& ctx, Node& node)
{
    auto expr = DynamicCast<Expr>(&node);
    auto lambda = expr ? DynamicCast<LambdaExpr>(&UnwrapParenExpr(*expr)) : nullptr;
    if (!lambda || !lambda->funcBody || ctx.funcArgReachable.count(lambda) == 0) {
        return Synthesize({ctx, SynPos::EXPR_ARG}, &node);
    }

    // A speculative join can hide pending literals in its result type. Re-synthesize the body
    // without deferral instead of defaulting or checking only the inferred function type.
    ResetLambdaForReinfer(ctx, *lambda);
    lambda->SetTy(SynLamExpr(ctx, *lambda, false));
    ctx.SkipSynForCorrectTy(*lambda);
    for (auto paren = DynamicCast<ParenExpr>(expr); paren; paren = DynamicCast<ParenExpr>(paren->expr.get())) {
        ctx.RemoveTypeCheckCache(*paren);
    }
    return expr == lambda ? lambda->GetTy() : Synthesize({ctx, SynPos::EXPR_ARG}, expr);
}

bool TypeChecker::TypeCheckerImpl::ChkLamExpr(ASTContext& ctx, ModalTy target, LambdaExpr& le)
{
    CJC_ASSERT(le.funcBody != nullptr && !le.funcBody->paramLists.empty());
    ClearInvalidTypeCheckCache(ctx, le, target);
    ctx.lastTargetTypeMap[&le] = target;
    if (target && target->IsAny()) {
        le.SetTy(SynthesizeWithoutLambdaReturnContext(ctx, le));
        (void)ReplaceIdealTy(le);
        if (!le.GetTy().IsCorrect()) {
            return false;
        }
        if (!typeManager.IsSubtype(le.GetTy(), target)) {
            // not subtype when the lambda is inferred to not have @~local
            DiagMismatchedTypesWithFoundTy(diag, le, target, le.GetTy());
            le.SetTy({TypeManager::GetInvalidTy()});
            return false;
        }
        return true;
    }
    if (le.TestAttr(AST::Attribute::C) && target && target->IsCType()) {
        le.SetTy(Synthesize({ctx, SynPos::EXPR_ARG}, &le));
        (void)ReplaceIdealTy(le);
        return le.GetTy().IsCorrect();
    }
    ModalTy targetTy = TypeCheckUtil::UnboxOptionType(target);
    if (!Ty::IsTyCorrect(targetTy) || !targetTy->IsFunc()) {
        auto ds = DiagSuppressor(diag);
        auto synTy = Synthesize({ctx, SynPos::EXPR_ARG}, &le);
        le.SetTy({TypeManager::GetInvalidTy()});
        if (!ds.HasError() && Ty::IsTyCorrect(synTy)) { // Only report type mismatch when no error happens.
            DiagMismatchedTypesWithFoundTy(diag, le, target, synTy);
        }
        ds.ReportDiag();
        return false;
    }
    if (targetTy.Mode().local == Mode::FULL) {
        DiagInvalidLocalFuncType(le);
        le.SetTy({TypeManager::GetInvalidTy()});
        return false;
    }

    bool chkSucceeded = false;
    { // Suppress errors if check lambda failed. Only report when type check succeed.
        auto ds = DiagSuppressor(diag);
        auto tgtTy = StaticCast<FuncTy>(targetTy.Ty());
        std::vector<ModalTy> lamParamTys;
        // Check arguments' types against parameters' types.
        bool paramsMatched = ChkLamParamTys(ctx, le, tgtTy->paramTys, lamParamTys);
        // In the check mode, a lambda's return type is explicitly given.
        // To ease the following check, we create a retType node from the given target type.
        le.funcBody->retType = MakeOwned<RefType>();
        le.funcBody->retType->begin = le.begin;
        le.funcBody->retType->end = le.end;
        le.funcBody->retType->SetTy(tgtTy->retTy);
        le.funcBody->retType->EnableAttr(AST::Attribute::COMPILER_ADD);
        ClearLambdaBodyForReCheck(le);

        // Should not be short-circuited.
        if (ChkLamBody(ctx, *le.funcBody) && paramsMatched) {
            ds.ReportDiag();
            // The call to GetFunctionTy is necessary to create (cached) CPointer types if necessary.
            ModalTy fnTy{typeManager.GetFunctionTy(lamParamTys, StaticCast<FuncTy*>(le.funcBody->DataTy())->retTy,
                {tgtTy->isC, tgtTy->isClosureTy, tgtTy->hasVariableLenArg})};
            le.funcBody->SetTy(fnTy.With(target.Mode()));
            le.SetTy(le.funcBody->GetTy());
            chkSucceeded = true;
        } else if (!paramsMatched && IsAnyParamTypeOmitted(le)) {
            // User omitted parameter's type. We should quit early.
            ds.ReportDiag();
            return false;
        }
    }
    if (chkSucceeded) {
        CheckLocalCaptures(ctx, le);
        return le.GetTy().IsCorrect();
    }
    // In the LSP that uses macros, the ast before the macro expansion needs to save the complete ty information to
    // prevent 'Synthesize' skipping child nodes in the lambda body due to cache.
    if (!ci->invocation.globalOptions.enableMacroInLSP) {
        ClearLambdaBodyForReCheck(le);
    }
    le.funcBody->retType.reset(nullptr);
    auto bodyTy = Synthesize({ctx, SynPos::EXPR_ARG}, le.funcBody.get());
    if (Ty::IsTyCorrect(bodyTy) && !typeManager.IsSubtype(bodyTy, targetTy)) {
        DiagMismatchedTypesWithFoundTy(diag, le, targetTy, bodyTy);
    }
    le.funcBody->SetTy({TypeManager::GetInvalidTy()});
    le.SetTy(le.funcBody->GetTy());
    return false;
}

bool TypeChecker::TypeCheckerImpl::ChkLamParamTys(
    ASTContext& ctx, LambdaExpr& le, const std::vector<AST::ModalTy>& tgtParamTys, std::vector<ModalTy>& lamParamTys)
{
    CJC_ASSERT(le.funcBody && !le.funcBody->paramLists.empty());
    if (le.funcBody->paramLists[0]->params.size() != tgtParamTys.size()) {
        auto& paramList = le.funcBody->paramLists[0];
        auto builder = diag.DiagnoseRefactor(DiagKindRefactor::sema_param_miss_match, *paramList);
        builder.AddMainHintArguments(std::to_string(tgtParamTys.size()), std::to_string(paramList->params.size()));
        return false;
    }
    size_t i = 0;
    for (auto& node : le.funcBody->paramLists[0]->params) {
        CJC_NULLPTR_CHECK(node);
        ModalTy paramTy = tgtParamTys[i]; // Caller guarantees the 'paramTy' is valid.
        if (!Check(ctx, paramTy, node.get())) {
            le.SetTy({TypeManager::GetInvalidTy()});
            return false;
        }
        // Lambda's parameter type not support auto box.
        // NOTE: lambda should not report parameter type mismatch, only report lambda type mismatchs.
        if (!typeManager.IsSubtype(paramTy, node->GetTy(), false, false)) {
            le.SetTy({TypeManager::GetInvalidTy()});
            return false;
        }
        lamParamTys.push_back(node->GetTy());
        i++;
    }
    return true;
}

bool TypeChecker::TypeCheckerImpl::ChkLamBody(ASTContext& ctx, FuncBody& lamFb)
{
    if (CheckFuncBody(ctx, lamFb) && lamFb.GetTy().IsCorrect() && lamFb.body->GetTy().IsCorrect()) {
        return true;
    }
    // Since the return type of lambda body is added in 'ChkLamExpr', all type mismatching errors are reported before.
    lamFb.SetTy({TypeManager::GetInvalidTy()});
    return false;
}
