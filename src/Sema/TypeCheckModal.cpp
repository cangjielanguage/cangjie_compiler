// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "Diags.h"
#include "JoinAndMeet.h"
#include "ScopeManager.h"
#include "TypeCheckUtil.h"
#include "TypeCheckerImpl.h"
#include "cangjie/AST/ASTContext.h"
#include "cangjie/AST/Create.h"
#include "cangjie/AST/Node.h"
#include "cangjie/AST/ScopeManagerApi.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/AST/Walker.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Sema/TypeManager.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace Cangjie {
using namespace AST;
using TypeCheckUtil::UnwrapParenExpr;

/// Insert caller-region boundaries for copy returns before implicit Option and interface conversions.
class CopyReturnExclaveInserter {
public:
    explicit CopyReturnExclaveInserter(TypeManager& type) : type{type} {}

    void Run(Package& pkg)
    {
        Walker(&pkg, [this](Ptr<Node> node) { return VisitPre(*node); },
            [this](Ptr<Node> node) { return VisitPost(*node); }).Walk();
    }

private:
    bool NeedsExclave(const Expr& value) const
    {
        if (frames.empty() || frames.back().second != 0 || !value.GetTy().IsCorrect() ||
            value.GetTy()->IsNothing() || !type.IsCopyType(value.DataTy())) {
            return false;
        }
        auto func = frames.back().first->funcDecl;
        if (func && func->TestAttr(Attribute::CONSTRUCTOR)) {
            return false;
        }
        auto funcTy = DynamicCast<FuncTy>(frames.back().first->DataTy());
        return funcTy && funcTy->retTy.IsCorrect() && funcTy->retTy.IsLocalType() &&
            funcTy->retTy.Ty() != value.DataTy();
    }

    /**
     * Capture a copy return value before closing the current region.
     * Before:
     *     return makeCopy()
     * After (stored in ReturnExpr::desugarExpr):
     *     {
     *         let $tmp = makeCopy()
     *         exclave { $tmp }
     *     }
     * For an implicit return, the final expression `makeCopy()` becomes the same two statements
     * at the end of the function body. For a nested return such as `option ?? return makeCopy()`,
     * the block stays at the return site so makeCopy() is evaluated only on that branch.
     * Implicit Some wrapping and interface conversion are added later, inside the exclave.
     */
    OwnedPtr<Block> Wrap(OwnedPtr<Expr> value) const
    {
        auto file = value->curFile;
        auto captured = MakeOwned<Block>();
        CopyBasicInfo(value.get(), captured.get());
        captured->SetTy({TypeManager::GetNothingTy()});
        auto temporary = CreateTmpVarDecl();
        CopyBasicInfo(value.get(), temporary.get());
        temporary->SetTy(value->GetTy());
        temporary->initializer = std::move(value);
        auto reference = CreateRefExpr(*temporary, *temporary->initializer);
        CopyNodeScopeInfo(reference.get(), temporary->initializer.get());

        auto exclave = MakeOwned<ExclaveExpr>();
        CopyBasicInfo(reference.get(), exclave.get());
        exclave->exclavePos = reference->begin;
        exclave->EnableAttr(Attribute::COMPILER_ADD);
        exclave->SetTy({TypeManager::GetNothingTy()});
        auto body = MakeOwned<Block>();
        CopyBasicInfo(reference.get(), body.get());
        // Preserve the expected return type for subsequent Some wrapping of the block value.
        body->SetTy(StaticCast<FuncTy>(frames.back().first->DataTy())->retTy);
        body->body.emplace_back(std::move(reference));
        exclave->body = std::move(body);
        captured->body.emplace_back(std::move(temporary));
        captured->body.emplace_back(std::move(exclave));
        AddCurFile(*captured, file);
        return captured;
    }

    VisitAction VisitPre(Node& node)
    {
        if (auto body = DynamicCast<FuncBody>(&node)) {
            auto func = body->funcDecl;
            frames.emplace_back(body, func && HasModifier(func->modifiers, TokenKind::EXCLAVE) ? 1 : 0);
            if (body->body && !body->body->body.empty()) {
                auto& last = body->body->body.back();
                if (auto value = DynamicCast<Expr>(last.get()); value && NeedsExclave(*value)) {
                    auto captured = Wrap(OwnedPtr<Expr>{StaticCast<Expr>(last.release())});
                    body->body->body.pop_back();
                    for (auto& statement : captured->body) {
                        body->body->body.emplace_back(std::move(statement));
                    }
                    body->body->SetTy({TypeManager::GetNothingTy()});
                }
            }
        } else if (Is<ExclaveExpr>(node) && !frames.empty()) {
            ++frames.back().second;
        } else if (auto returned = DynamicCast<ReturnExpr>(&node);
            returned && returned->expr && !returned->desugarExpr && NeedsExclave(*returned->expr)) {
            auto value = std::move(returned->expr);
            returned->desugarExpr = Wrap(std::move(value));
        }
        return VisitAction::WALK_CHILDREN;
    }

    VisitAction VisitPost(Node& node)
    {
        if (Is<ExclaveExpr>(node) && !frames.empty()) {
            --frames.back().second;
        } else if (Is<FuncBody>(node)) {
            frames.pop_back();
        }
        return VisitAction::WALK_CHILDREN;
    }

    TypeManager& type;
    std::vector<std::pair<Ptr<FuncBody>, size_t>> frames;
};

void TypeChecker::TypeCheckerImpl::InsertExclaveForCopyReturns(Package& pkg)
{
    CopyReturnExclaveInserter{typeManager}.Run(pkg);
}

/// Check 'Copyable' is only used as a struct supertype or a generic upper bound
struct CopyableTyChecker {
    CopyableTyChecker(DiagnosticEngine& diag, TypeManager& tm) : d(diag), type(tm)
    {
    }

    void Check(Package& pkg)
    {
        Walker walker(&pkg, [this](Node* node) -> VisitAction { return Visit(node); });
        walker.Walk();
    }

private:
    VisitAction Visit(Node* node)
    {
        if (node->astKind == ASTKind::PACKAGE || node->astKind == ASTKind::FILE) {
            return VisitAction::WALK_CHILDREN;
        }
        if (node->TestAnyAttr(Attribute::IS_BROKEN, Attribute::HAS_BROKEN)) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto id = DynamicCast<InheritableDecl>(node)) {
            CheckInheritableDecl(*id);
        }
        if (auto gc = DynamicCast<GenericConstraint>(node)) {
            CheckGenericConstraint(*gc);
        }
        if (auto var = DynamicCast<VarDecl>(node)) {
            CheckVarDecl(*var);
        }
        if (auto var = DynamicCast<VarWithPatternDecl>(node)) {
            CheckTypeNode(var->type.get());
        }
        if (auto pat = DynamicCast<Pattern>(node)) {
            CheckPattern(*pat);
        }
        if (node->IsFuncLike()) {
            CheckFuncReturnTy(*node);
        }
        if (auto tad = DynamicCast<TypeAliasDecl>(node)) {
            CheckTypeAliasDecl(*tad);
        }
        if (auto ed = DynamicCast<ExtendDecl>(node)) {
            CheckExtendDecl(*ed);
        }
        if (auto re = DynamicCast<NameReferenceExpr>(node)) {
            CheckExprTypeArgs(*re);
        }
        if (auto isExpr = DynamicCast<IsExpr>(node)) {
            CheckTypeNode(isExpr->isType.get());
        }
        if (auto asExpr = DynamicCast<AsExpr>(node)) {
            CheckTypeNode(asExpr->asType.get());
        }
        return VisitAction::WALK_CHILDREN;
    }

    void CheckInheritableDecl(InheritableDecl& id)
    {
        for (auto& super : id.inheritedTypes) {
            if (super && super->GetTy().IsCorrect()) {
                CheckModalTy(super->GetTy(), *super, true);
            }
        }
    }

    void CheckGenericConstraint(GenericConstraint& gc)
    {
        for (auto& upper : gc.upperBounds) {
            if (upper && upper->GetTy().IsCorrect()) {
                CheckModalTy(upper->GetTy(), *upper, true);
            }
        }
    }

    void CheckVarDecl(VarDecl& var)
    {
        if (var.parentPattern != nullptr) {
            return;
        }
        if (var.GetTy().IsCorrect()) {
            CheckModalTy(var.GetTy(), var, false);
        }
    }

    void CheckPattern(Pattern& pat)
    {
        switch (pat.astKind) {
            case ASTKind::TYPE_PATTERN: {
                auto tp = StaticCast<TypePattern>(&pat);
                if (tp->GetTy().IsCorrect()) {
                    CheckModalTy(tp->GetTy(), *tp, false);
                }
                break;
            }
            case ASTKind::EXCEPT_TYPE_PATTERN: {
                auto etp = StaticCast<ExceptTypePattern>(&pat);
                for (auto& tyNode : etp->types) {
                    CheckTypeNode(tyNode.get());
                }
                break;
            }
            case ASTKind::COMMAND_TYPE_PATTERN: {
                auto ctp = StaticCast<CommandTypePattern>(&pat);
                for (auto& tyNode : ctp->types) {
                    CheckTypeNode(tyNode.get());
                }
                break;
            }
            default:
                break;
        }
    }

    void CheckFuncReturnTy(Node& funcLike)
    {
        if (!funcLike.GetTy().IsCorrect()) {
            return;
        }
        auto body = TypeCheckUtil::GetFuncBody(funcLike);
        if (body == nullptr) {
            return;
        }
        if (body->retType && body->retType->GetTy().IsCorrect()) {
            CheckModalTy(body->retType->GetTy(), *body->retType, false);
            return;
        }
        if (auto ft = DynamicCast<FuncTy>(funcLike.DataTy())) {
            CheckModalTy(ft->retTy, funcLike, false);
        }
    }

    void CheckTypeAliasDecl(TypeAliasDecl& tad)
    {
        if (tad.GetTy().IsCorrect()) {
            CheckModalTy(tad.GetTy(), tad, false);
        }
    }

    void CheckExtendDecl(ExtendDecl& ed)
    {
        CheckTypeNode(ed.extendedType.get());
    }

    void CheckExprTypeArgs(NameReferenceExpr& re)
    {
        if (re.compilerAddedTyArgs) {
            return;
        }
        for (auto& ta : re.typeArguments) {
            CheckTypeNode(ta.get());
        }
    }

    void CheckTypeNode(Type* tyNode)
    {
        if (tyNode && tyNode->GetTy().IsCorrect()) {
            CheckModalTy(tyNode->GetTy(), *tyNode, false);
        }
    }

    void CheckModalTy(ModalTy ty, const Node& at, bool allowRootCopyable)
    {
        if (!ty.IsCorrect()) {
            return;
        }
        CheckDataTy(ty.Ty(), at, allowRootCopyable);
    }

    void CheckDataTy(DataTy ty, const Node& at, bool allowRootCopyable)
    {
        if (!Ty::IsTyCorrect(ty)) {
            return;
        }
        if (type.IsCopyInterfaceTy(ty)) {
            if (!allowRootCopyable) {
                d.DiagnoseRefactor(DiagKindRefactor::sema_illegal_copy_type_usage, at);
            }
            return;
        }
        if (auto ft = DynamicCast<FuncTy>(ty)) {
            for (auto& paramTy : ft->paramTys) {
                CheckModalTy(paramTy, at, false);
            }
            CheckModalTy(ft->retTy, at, false);
            return;
        }
        for (auto arg : ty->TyArgs()) {
            CheckDataTy(arg, at, false);
        }
    }

    DiagnosticEngine& d;
    TypeManager& type;
};

/// Which clause of a TryExpr a forbidden-context entry marks (NONE for non-try sites).
enum class ForbiddenTryPart : uint8_t {
    NONE,
    TRY_BLOCK,
    CATCH_BLOCK,
    HANDLE_BLOCK,
};

/// One entry on the forbidden-context stack: an AST site where exclave is banned,
/// plus (for a TryExpr) which clause the walk is inside, so diagnostics can name it.
struct ForbiddenContextEntry {
    Ptr<const Node> node;
    ForbiddenTryPart part = ForbiddenTryPart::NONE;
};

/// All checks:
/// 1. Check return expression of a function body cannot have internal @local! type
/// 2. Check global var cannot have local type
/// 3. Check call expr args cannot be external @local! type if the param is @local! nor Copy
/// 4. Check validity of struct inheriting Copyable
/// 5. Check local of captured variables
/// 6. Check non-struct types cannot inherit Copyable (in PreCheckInvalidInherit);
///    extend of non-struct cannot inherit Copyable (in CheckExtendInterfaces)
/// 7. Check assignment/member-assignment
/// 8. Check exclave expr is inside a func-like body whose signature has a non copy local! or local? return type, or
///    non copy local! param type; not in global/static initializer
/// 9. Check exclave expr is not nested inside another exclave or exclave function
/// 10. Check exclave expr is not in static init, finalizer, main, spawn, or try/catch/handle block
/// 11. Check abstract func cannot be exclave
/// 12. Check instance&static member var is of data type
/// 13. Check instance member var does not have initializer when there are mixed local type init
/// 14. Check the whole body of local?/local! constructor must be in exclave expr
/// 15. Check finalizer this mode is supermode of all ctor this mode
/// 16. Check type arguments of a type are data type (function type allowed); skip for function type and fun call
/// 17. Check 'Copyable' is only used as a struct supertype or a generic upper bound
/// 18. Check spawn does not refer to a non-copy local variable declared outside it
/// 19. Check declaration-time initialization of a local var follows the assignment rule
struct ModalTypeChecker {
    ModalTypeChecker(DiagnosticEngine& diag, TypeManager& m) : d(diag), type{m}
    {
    }

    /// `this`/`super` may be parenthesized, e.g. `(this).member`. Being a class member, it hides
    /// `AST::IsThisOrSuper` and suppresses ADL, so the same name causes no ambiguity.
    static bool IsThisOrSuper(const Expr& expr)
    {
        const Expr* e = &expr;
        while (e && e->astKind == ASTKind::PAREN_EXPR) {
            e = StaticCast<ParenExpr>(e)->expr.get();
        }
        return e && AST::IsThisOrSuper(*e);
    }

    void Check(const ASTContext& ctx, Package& pkg)
    {
        CopyableTyChecker copyableTyChecker{d, type};
        copyableTyChecker.Check(pkg);

        Walker walker(&pkg, [this, &ctx](Ptr<Node> node) { return VisitPre(ctx, node); },
            [this](Ptr<Node> node) { return VisitPost(node); });
        walker.Walk();
    }

    /// Parameters (including captured parameters and this/super), their fields and tuple/VArray elements are external.
    /// All other expressions are internal; inside an exclave every local! expression is internal.
    bool IsExternalLocal(const ASTContext& ctx, const Expr& expr)
    {
        CJC_ASSERT(expr.TyMode().local != Mode::NOT);
        if (expr.IsReferenceExpr() && Is<PropDecl>(expr.GetTarget())) {
            return false;
        }
        if (IsInExclaveExpr(ctx, expr)) {
            return false;
        }
        if (auto paren = DynamicCast<ParenExpr>(&expr)) {
            return paren->expr && IsExternalLocal(ctx, *paren->expr);
        }
        if (auto sub = DynamicCast<SubscriptExpr>(&expr)) {
            return (sub->isTupleAccess || sub->IsVArrayAccess()) && IsExternalLocal(ctx, *sub->baseExpr);
        }
        auto isInstanceField = [](Ptr<Decl> target) {
            return target && target->astKind == ASTKind::VAR_DECL && target->IsMemberDecl() &&
                !target->TestAttr(Attribute::ENUM_CONSTRUCTOR) && !IsGlobalOrStaticVar(*target);
        };
        if (auto ref = DynamicCast<RefExpr>(&expr)) {
            return ref->isThis || ref->isSuper || Is<FuncParam>(ref->GetTarget()) ||
                isInstanceField(ref->GetTarget());
        }
        if (auto ma = DynamicCast<MemberAccess>(&expr)) {
            auto target = ma->GetTarget();
            if (target && target->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
                return false;
            }
            return IsExternalLocal(ctx, *ma->baseExpr);
        }
        return false;
    }

    /// True if a result source of a multi-result expression may hold a non copy external @local! value.
    /// Inside an exclave all local! values are internal, so there is no external branch.
    bool HasExternalLocalBranch(const ASTContext& ctx, const Expr& expr)
    {
        if (IsInExclaveExpr(ctx, expr)) {
            return false;
        }
        if (auto paren = DynamicCast<ParenExpr>(&expr)) {
            return paren->expr && HasExternalLocalBranch(ctx, *paren->expr);
        }
        auto mayBeExternal = [this, &ctx](Ptr<Expr> e) {
            if (!e || !e->GetTy().IsCorrect() || e->GetTy()->IsNothing() || type.IsCopyType(e->DataTy())) {
                return false;
            }
            // A branch already inferred as @local? may hold an internal value.
            return e->TyMode().local == Mode::HALF ||
                (e->TyMode().local == Mode::FULL && IsExternalLocal(ctx, *e));
        };
        // The value of a branch block is its last expr (or decl); else-if keeps its nested if expr.
        auto branchValue = [](Ptr<Expr> e) {
            while (auto block = DynamicCast<Block>(e)) {
                e = DynamicCast<Expr>(block->GetLastExprOrDecl());
            }
            return e;
        };
        if (auto ie = DynamicCast<IfExpr>(&expr)) {
            return mayBeExternal(branchValue(ie->thenBody.get())) || mayBeExternal(branchValue(ie->elseBody.get()));
        }
        if (auto me = DynamicCast<MatchExpr>(&expr)) {
            for (auto& mc : me->matchCases) {
                if (mc && mayBeExternal(branchValue(mc->exprOrDecls.get()))) {
                    return true;
                }
            }
            for (auto& mco : me->matchCaseOthers) {
                if (mco && mayBeExternal(branchValue(mco->exprOrDecls.get()))) {
                    return true;
                }
            }
            return false;
        }
        if (auto te = DynamicCast<TryExpr>(&expr)) {
            if (mayBeExternal(branchValue(te->tryBlock.get()))) {
                return true;
            }
            for (auto& cb : te->catchBlocks) {
                if (cb && mayBeExternal(branchValue(cb.get()))) {
                    return true;
                }
            }
            for (auto& h : te->handlers) {
                if (h.block && mayBeExternal(branchValue(h.block.get()))) {
                    return true;
                }
            }
        }
        if (auto be = DynamicCast<BinaryExpr>(&expr); be && be->op == TokenKind::COALESCING) {
            return mayBeExternal(be->leftExpr) || mayBeExternal(be->rightExpr);
        }
        return false;
    }

private:
    VisitAction VisitPre(const ASTContext& ctx, Ptr<Node> node)
    {
        if (node->astKind == ASTKind::PACKAGE || node->astKind == ASTKind::FILE) {
            return VisitAction::WALK_CHILDREN;
        }
        if (node->TestAnyAttr(Attribute::IS_BROKEN, Attribute::HAS_BROKEN)) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto decl = DynamicCast<StructDecl>(node)) {
            // Direct `struct S <: Copyable`; extend-of-struct is checked via ExtendDecl below.
            if (InheritsCopyable(*decl)) {
                CheckCopyType(*decl);
            }
            CheckMemberVarModality(*decl);
            if (HasMixedLocalTypeInit(*decl)) {
                CheckMemberVarInitalizer(*decl);
            }
        }
        if (auto ed = DynamicCast<ExtendDecl>(node)) {
            CheckExtendCopyable(*ed);
        }
        if (auto decl = DynamicCast<ClassDecl>(node)) {
            if (HasMixedLocalTypeInit(*decl)) {
                CheckMemberVarInitalizer(*decl);
            }
            CheckMemberVarModality(*decl);
        }
        if (auto var = DynamicCast<VarDeclAbstract>(node)) {
            if (!var->GetTy().IsCorrect()) {
                return VisitAction::SKIP_CHILDREN;
            }
            CheckGlobalVarModalType(*var);
            if (!var->IsStaticOrGlobal()) {
                CheckVarDeclInitializer(ctx, *var);
            }
        }
        if (auto call = DynamicCast<CallExpr>(node)) {
            if (!call->GetTy().IsCorrect()) {
                return VisitAction::SKIP_CHILDREN;
            }
            CheckCallExpr(ctx, *call);
        }
        if (auto loop = DynamicCast<ForInExpr>(node); loop && loop->GetTy().IsCorrect()) {
            CheckExternalReceiver(ctx, *loop->inExpression, loop->inExpression->TyMode());
        }
        if (auto assign = DynamicCast<AssignExpr>(node)) {
            CheckAssignExpr(ctx, *assign);
        }
        if (node->IsFuncLike()) {
            if (!node->GetTy().IsCorrect()) {
                return VisitAction::SKIP_CHILDREN;
            }
            CheckReturnModalType(ctx, *node);
        }
        if (auto te = DynamicCast<TryExpr>(node)) {
            WalkTryExpr(ctx, *te);
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto lambda = DynamicCast<LambdaExpr>(node)) {
            PushForbiddenContext(lambda);
        }
        if (auto func = DynamicCast<FuncDecl>(node)) {
            PushForbiddenContext(func);
            CheckAbstractExclaveFunc(*func);
            CheckWholeBodyIsExclave(*func);
            if (func->IsFinalizer()) {
                CheckFinalizerThisParam(*func);
            }
            // Default-value exprs cannot capture a `@local!` variable of non copy type
            if (func->funcBody && !func->funcBody->paramLists.empty()) {
                for (auto& fp : func->funcBody->paramLists[0]->params) {
                    if (fp && fp->assignment) {
                        CheckDefaultValueRefersToNonCopyLocalParam(ctx, *fp->assignment);
                    }
                }
            }
            CheckExclaveModifierInInvalidFunSig(*func);
        }
        if (auto spawn = DynamicCast<SpawnExpr>(node)) {
            PushForbiddenContext(spawn);
            CheckLocalVarRefOutsideSpawn(ctx, *spawn);
        }
        if (auto exclave = DynamicCast<ExclaveExpr>(node)) {
            CheckNestedExclave(ctx, *exclave);
            if (!CheckExclaveInForbiddenContext(ctx, *exclave)) {
                CheckExclaveInInvalidFunSig(ctx, *exclave);
            }
        }
        if (auto ref = DynamicCast<RefExpr>(node)) {
            CheckLocalVarRefOutsideExclave(ctx, *ref);
        }
        return VisitAction::WALK_CHILDREN;
    }

    /// A non-copy local variable declared outside a spawn cannot be referred to from inside that spawn.
    void CheckLocalVarRefOutsideSpawn(const ASTContext& ctx, const SpawnExpr& spawn)
    {
        if (!spawn.task) {
            return;
        }
        // Nested spawn is checked by its own visit. Vars declared there are not in this spawn.
        std::unordered_set<Ptr<Decl>> declared;
        Walker collect(spawn.task.get(), [&declared](Ptr<Node> node) {
            if (Is<SpawnExpr>(node)) { // skip nested spawn, but didn't skip nested funs
                return VisitAction::SKIP_CHILDREN;
            }
            if (Is<VarDecl>(node) || Is<FuncDecl>(node)) {
                declared.insert(StaticCast<Decl>(node));
            }
            return VisitAction::WALK_CHILDREN;
        });
        collect.Walk();
        Walker refs(spawn.task.get(), [this, &ctx, &declared](Ptr<Node> node) {
            if (Is<SpawnExpr>(node)) {
                return VisitAction::SKIP_CHILDREN;
            }
            if (auto ref = DynamicCast<RefExpr>(node)) {
                DiagLocalVarRefOutsideSpawn(ctx, *ref, declared);
            }
            return VisitAction::WALK_CHILDREN;
        });
        refs.Walk();
    }

    /// Check outer local? captures, including parameters, local functions and implicit/explicit this.
    /// Non-copy local! captures are already rejected by CheckLocalCaptures during type checking.
    void DiagLocalVarRefOutsideSpawn(
        const ASTContext& ctx, const RefExpr& ref, const std::unordered_set<Ptr<Decl>>& declared)
    {
        auto captured = ref.GetTarget();
        if (!captured) {
            return;
        }
        auto capturedTy = ref.GetTy();
        std::string name = captured->identifier.Val();
        if (IsThisOrSuper(ref) || (captured->IsMemberDecl() &&
            !captured->TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC, Attribute::CONSTRUCTOR))) {
            auto method = ScopeManager::GetCurSatisfiedSymbolUntilTopLevel(ctx, ref.scopeName, [](Symbol& sym) {
                auto func = DynamicCast<FuncDecl>(sym.node);
                return func && TypeManager::HasThisParam(*func);
            });
            if (!method) {
                return;
            }
            captured = StaticCast<FuncDecl>(method->node);
            capturedTy = type.GetThisParamTy(*StaticCast<FuncDecl>(captured));
            name = "this";
        } else if ((!Is<VarDecl>(captured) && !Is<FuncDecl>(captured)) ||
            captured->TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC, Attribute::CONSTRUCTOR)) {
            return;
        }
        if (!capturedTy.IsCorrect() || capturedTy.Mode().local != Mode::HALF ||
            type.IsCopyType(capturedTy.Ty()) || declared.count(captured) != 0) {
            return;
        }
        auto builder = d.DiagnoseRefactor(DiagKindRefactor::sema_cannot_access_local_var_outside_exclave, ref,
            name, capturedTy.String(), std::string{"spawn"});
        if (Is<VarDecl>(captured)) {
            builder.AddHint(MakeRange(captured->begin, captured->end), "variable declared here");
        }
    }

    /// Find the nearest lexical exclave expression or exclave function across nested function scopes.
    Symbol* GetLexicallyEnclosingExclave(const ASTContext& ctx, const Node& node)
    {
        return ScopeManager::GetCurSatisfiedSymbolUntilTopLevel(ctx, node.scopeName, [](Symbol& sym) {
            if (Is<ExclaveExpr>(sym.node)) {
                return true;
            }
            auto func = DynamicCast<FuncDecl>(sym.node);
            return func && HasModifier(func->modifiers, TokenKind::EXCLAVE);
        });
    }

    /// A local variable or a local function of non-copy @local! or @local? type declared outside an exclave cannot
    /// be referred to from inside that exclave, because a local function is a closure as well.
    void CheckLocalVarRefOutsideExclave(const ASTContext& ctx, const RefExpr& ref)
    {
        auto target = ref.GetTarget();
        auto var = DynamicCast<VarDecl>(target);
        auto func = DynamicCast<FuncDecl>(target);
        if (!var && !func) {
            return;
        }
        // Member var refs are considered refs to this, which is a func param.
        if (IsThisOrSuper(ref) || Is<FuncParam>(target)) {
            return;
        }
        if (var) {
            // Properties are checked somewhere else, so only plain local variables are restricted here.
            if (var->astKind == ASTKind::PROP_DECL || IsGlobalOrStaticVar(*var)) {
                return;
            }
        } else if (func->IsMemberDecl() || func->funcBody == nullptr ||
            func->TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC, Attribute::CONSTRUCTOR)) {
            return;
        }
        auto targetTy = target->GetTy();
        if (!targetTy.IsCorrect() || targetTy.IsDataType() || type.IsCopyType(targetTy.Ty())) {
            return;
        }
        auto exclave = GetLexicallyEnclosingExclave(ctx, ref);
        if (!exclave || exclave == GetLexicallyEnclosingExclave(ctx, *target)) {
            return;
        }
        auto builder = d.DiagnoseRefactor(DiagKindRefactor::sema_cannot_access_local_var_outside_exclave, ref,
            std::string{target->identifier.Val()}, targetTy.String(), "exclave");
        builder.AddHint(
            MakeRange(target->begin, target->end), var ? "variable declared here" : "function declared here");
    }

    VisitAction VisitPost(Ptr<Node> node)
    {
        // VisitPre may return SKIP_CHILDREN before pushing (broken nodes, ill-typed func-like),
        // while VisitPost still runs; pop only when this node is the frame on top of the stack.
        if ((Is<SpawnExpr>(node) || Is<LambdaExpr>(node) || Is<FuncDecl>(node)) &&
            !forbiddenContext.empty() && forbiddenContext.back().node == node) {
            PopForbiddenContext();
        }
        return VisitAction::WALK_CHILDREN;
    }

    void PushForbiddenContext(Ptr<const Node> node, ForbiddenTryPart part = ForbiddenTryPart::NONE)
    {
        forbiddenContext.push_back({node, part});
    }

    void PopForbiddenContext()
    {
        if (!forbiddenContext.empty()) {
            forbiddenContext.pop_back();
        }
    }

    const ForbiddenContextEntry* GetCurrentFrameForbiddenContext() const
    {
        // Func-like frames stop the search; main/finalizer/static init frames are themselves forbidden.
        // Skip a spawn's task lambda (and only it) so the SpawnExpr below remains visible.
        for (auto it = forbiddenContext.rbegin(); it != forbiddenContext.rend(); ++it) {
            auto node = it->node;
            if (node->IsFuncLike()) {
                auto outer = std::next(it);
                if (outer != forbiddenContext.rend() && Is<SpawnExpr>(outer->node) &&
                    StaticCast<SpawnExpr>(outer->node)->task.get() == node) {
                    continue;
                }
                return IsForbiddenFuncLike(*node) ? &*it : nullptr;
            }
            return &*it;
        }
        return nullptr;
    }

    static bool IsForbiddenFuncLike(const Node& node)
    {
        auto func = DynamicCast<FuncDecl>(&node);
        if (!func) {
            return false;
        }
        if (func->TestAttr(Attribute::MAIN_ENTRY) || func->IsFinalizer()) {
            return true;
        }
        return func->TestAttr(Attribute::CONSTRUCTOR) && func->TestAttr(Attribute::STATIC);
    }

    void WalkSubtree(const ASTContext& ctx, Ptr<Node> node)
    {
        if (!node) {
            return;
        }
        Walker walker(node, [this, &ctx](Ptr<Node> n) { return VisitPre(ctx, n); },
            [this](Ptr<Node> n) { return VisitPost(n); });
        walker.Walk();
    }

    void WalkInForbiddenContext(const ASTContext& ctx, Ptr<const Node> marker, Ptr<Node> node,
        ForbiddenTryPart part = ForbiddenTryPart::NONE)
    {
        PushForbiddenContext(marker, part);
        WalkSubtree(ctx, node);
        PopForbiddenContext();
    }

    void WalkTryExpr(const ASTContext& ctx, const TryExpr& te)
    {
        for (auto& resource : te.resourceSpec) {
            WalkSubtree(ctx, resource.get());
        }
        // The marker is the TryExpr itself; the part selects the clause name in diagnostics.
        WalkInForbiddenContext(ctx, &te, te.tryBlock.get(), ForbiddenTryPart::TRY_BLOCK);
        for (auto& catchPattern : te.catchPatterns) {
            WalkSubtree(ctx, catchPattern.get());
        }
        for (auto& catchBlock : te.catchBlocks) {
            WalkInForbiddenContext(ctx, &te, catchBlock.get(), ForbiddenTryPart::CATCH_BLOCK);
        }
        if (!te.desugarExpr) {
            for (const auto& handler : te.handlers) {
                WalkInForbiddenContext(ctx, &te, handler.commandPattern.get(), ForbiddenTryPart::HANDLE_BLOCK);
                WalkInForbiddenContext(ctx, &te, handler.block.get(), ForbiddenTryPart::HANDLE_BLOCK);
                WalkInForbiddenContext(ctx, &te, handler.desugaredLambda.get(), ForbiddenTryPart::HANDLE_BLOCK);
            }
        }
        WalkSubtree(ctx, te.finallyBlock.get());
        WalkSubtree(ctx, te.tryLambda.get());
        WalkSubtree(ctx, te.finallyLambda.get());
    }

    // The caller has established that the source expression is external. Return true if source is a subtype of
    // target without implicit Some wrapping and, for an interface target, source is a class or interface.
    // Return false for incompatible types or conversions that create an internal box in the current region.
    bool PreservesExternalLocal(ModalTy source, ModalTy target) const
    {
        return (!target->IsInterface() || source->IsClassLike()) && type.IsSubtype(source, target, true, false);
    }

    // Check the original values. Copy returns acquire their caller-region boundary before implicit boxing.
    void CheckReturnModalType(const ASTContext& ctx, Node& func)
    {
        auto body = TypeCheckUtil::GetFuncBody(func);
        if (!body || !body->retType || !body->retType->GetTy().IsCorrect()) {
            return;
        }
        auto r = CollectReturnedExpr(*body);
        auto retTy = StaticCast<FuncTy>(func.DataTy())->retTy;
        for (auto& e : r) {
            if (IsInExclaveExpr(ctx, *e)) {
                continue;
            }
            auto eTy = e->GetTy();
            if (!eTy.IsCorrect() || eTy->IsNothing() || type.IsCopyType(eTy.Ty()) || eTy.IsDataType() ||
                (eTy.IsLocalType() && IsExternalLocal(ctx, *e) && PreservesExternalLocal(eTy, retTy))) {
                continue;
            }
            DiagInternalLocalReturn(*e, retTy.Mode());
        }
    }

    void CheckNestedExclave(const ASTContext& ctx, const ExclaveExpr& expr)
    {
        auto outFun = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, expr.scopeName);
        if (!outFun) {
            // skip exclave outside fun
            return;
        }
        if (auto outerExclave = ScopeManager::GetCurSatisfiedSymbolUntilTopLevel(ctx, expr.scopeName,
            [e = &expr](Symbol& sym) { return sym.node != e && sym.node->astKind == ASTKind::EXCLAVE_EXPR; })) {
            auto outerOutFun = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, outerExclave->scopeName);
            if (outerOutFun && outerOutFun->node == outFun->node) {
                DiagNestedExclave(expr, *outerExclave->node);
            }
        } else if (auto fd = DynamicCast<FuncDecl>(outFun->node)) {
            if (HasModifier(fd->modifiers, TokenKind::EXCLAVE)) {
                DiagNestedExclave(expr, *fd);
            }
        }
    }

    /// Abstract funcs (no body in abstract class / interface) cannot be `exclave`.
    void CheckAbstractExclaveFunc(const FuncDecl& fd)
    {
        if (!fd.TestAttr(Attribute::ABSTRACT) || !HasModifier(fd.modifiers, TokenKind::EXCLAVE)) {
            return;
        }
        d.DiagnoseRefactor(DiagKindRefactor::sema_abstract_exclave_func, fd, MakeRange(fd.identifier),
            std::string{fd.identifier.Val()});
    }

    void DiagNestedExclave(const ExclaveExpr& expr, const Node& outerNode)
    {
        auto db = d.DiagnoseRefactor(DiagKindRefactor::sema_nested_exclave, expr);
        db.AddHint(MakeRange(outerNode.begin, outerNode.end));
    }

    /// Default-value exprs cannot capture a `@local!` variable of non copy type: other params,
    /// in-scope locals, or implicit-`this` members when `this` is `@local!` non copy type.
    void CheckDefaultValueRefersToNonCopyLocalParam(const ASTContext& ctx, Node& assignment)
    {
        std::unordered_set<Ptr<FuncParam>> localParams;
        std::function<VisitAction(Ptr<Node>)> visit = [this, &ctx, &localParams, &visit](Ptr<Node> node) {
            if (auto expr = DynamicCast<Expr>(node); expr && expr->desugarExpr) {
                Walker(expr->desugarExpr.get(), visit).Walk();
                return VisitAction::SKIP_CHILDREN;
            }
            // Parameters declared within the default value are not captures.
            if (auto param = DynamicCast<FuncParam>(node)) {
                localParams.insert(param);
            }
            auto ref = DynamicCast<RefExpr>(node);
            if (!ref) {
                return VisitAction::WALK_CHILDREN;
            }
            if (IsThisOrSuper(*ref)) {
                if (IsInNonCopyFullLocalThis(ctx, *ref)) {
                    DiagBadCaptureInDefaultParam(*ref, "this");
                }
                return VisitAction::WALK_CHILDREN;
            }
            // FuncParam ref: flag if it is `@local!` non copy type.
            if (auto param = DynamicCast<FuncParam>(ref->GetTarget())) {
                auto paramTy = param->GetTy();
                if (localParams.count(param) == 0 && IsNonCopyLocalTy(paramTy) && paramTy.Mode().local == Mode::FULL) {
                    DiagBadCaptureInDefaultParam(*ref, std::string{param->identifier.Val()});
                }
                return VisitAction::WALK_CHILDREN;
            }
            // VarDecl ref: local var or implicit-`this` member access.
            if (auto var = DynamicCast<VarDecl>(ref->GetTarget())) {
                if (var->TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC, Attribute::ENUM_CONSTRUCTOR)) {
                    return VisitAction::WALK_CHILDREN;
                }
                // Implicit-`this` member: flag if `this` is `@local!` non copy type.
                if (var->IsMemberDecl() && IsInNonCopyFullLocalThis(ctx, *ref)) {
                    DiagBadCaptureInDefaultParam(*ref, std::string{var->identifier.Val()});
                    return VisitAction::WALK_CHILDREN;
                }
                // Local var: flag if it is `@local!` non copy type.
                auto varTy = var->GetTy();
                if (IsNonCopyLocalTy(varTy) && varTy.Mode().local == Mode::FULL) {
                    DiagBadCaptureInDefaultParam(*ref, std::string{var->identifier.Val()});
                }
                return VisitAction::WALK_CHILDREN;
            }
            return VisitAction::WALK_CHILDREN;
        };
        Walker(&assignment, visit).Walk();
    }

    /// True if the enclosing function (looked up from `ref`) is a non-static member function whose
    /// `this` is `@local!` non copy type.
    bool IsInNonCopyFullLocalThis(const ASTContext& ctx, const Expr& ref)
    {
        auto fn = ScopeManager::GetCurSatisfiedSymbolUntilTopLevel(
            ctx, ref.scopeName, [](const Symbol& sym) {
                if (auto func = DynamicCast<FuncDecl>(sym.node)) {
                    return Is<InheritableDecl>(func->outerDecl);
                }
                return false;
            });
        if (!fn) {
            return false;
        }
        auto fd = StaticCast<FuncDecl>(fn->node);
        if (!type.HasThisParam(*fd)) {
            return false;
        }
        auto thisTy = type.GetThisParamTy(*fd);
        return IsNonCopyLocalTy(thisTy) && thisTy.Mode().local == Mode::FULL;
    }

    /// Emit `sema_bad_capture_local` for a `@local!` non copy type var referenced from a default-value expr.
    void DiagBadCaptureInDefaultParam(const Expr& ref, std::string name)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_bad_capture_local, ref, "@local!",
            std::move(name), "default", "parameter");
    }

    /// Exclave must be in a func that has a
    /// non-copy @local! parameter, or non copy local! or local? return type.
    void CheckExclaveInInvalidFunSig(const ASTContext& ctx, const ExclaveExpr& expr)
    {
        std::string scopeName = ScopeManagerApi::GetScopeNameWithoutTail(expr.scopeName);
        auto refFuncBody = TypeCheckUtil::GetCurFuncBody(ctx, scopeName);
        if (!refFuncBody || !IsExclaveInFuncBodyStatement(*refFuncBody, expr)) {
            DiagExclaveOutsideFunc(expr);
            return;
        }
        auto funcSym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, scopeName);
        if (!funcSym || !funcSym->node || !FuncLikeSignatureAllowsExclave(*funcSym->node)) {
            DiagExclaveInvalidFuncSignature(expr);
        }
    }

    /// check exclave func with the same logic as exclave block
    void CheckExclaveModifierInInvalidFunSig(const FuncDecl& func)
    {
        const Modifier* mod{};
        for (auto& m : func.modifiers) {
            if (m.modifier == TokenKind::EXCLAVE) {
                mod = &m;
                break;
            }
        }
        if (!mod) {
            return;
        }
        if (!FuncLikeSignatureAllowsExclave(func)) {
            DiagExclaveInvalidFuncSignature(*mod);
        }
    }

    bool IsExclaveInFuncBodyStatement(const FuncBody& fb, const ExclaveExpr& ee)
    {
        if (!fb.body) {
            return false;
        }
        bool found = false;
        Walker walker(fb.body.get(), [&ee, &found](Node* node) -> VisitAction {
            if (node == &ee) {
                found = true;
                return VisitAction::STOP_NOW;
            }
            return VisitAction::WALK_CHILDREN;
        });
        walker.Walk();
        return found;
    }

    bool FuncLikeSignatureAllowsExclave(const Node& funcLike)
    {
        if (!funcLike.GetTy().IsCorrect()) {
            return false;
        }
        auto funcTy = DynamicCast<FuncTy>(funcLike.DataTy());
        if (!funcTy) {
            return false;
        }
        if (IsNonCopyLocalTy(funcTy->retTy)) {
            return true;
        }
        // Params and `this`: only non-copy @local! enables exclave.
        auto isNonCopyLocalFull = [this](ModalTy ty) {
            return !type.IsCopyType(ty.Ty()) && ty.Mode().local == Mode::FULL;
        };
        for (auto& paramTy : funcTy->paramTys) {
            if (isNonCopyLocalFull(paramTy)) {
                return true;
            }
            // A placeholder parameter (unsolved lambda parameter) may be inferred as
            // @local! from the callee's formal type, so allow exclave during inference.
            if (paramTy.Ty() && paramTy.Ty()->IsPlaceholder()) {
                return true;
            }
        }
        if (auto func = DynamicCast<FuncDecl>(&funcLike); func && type.HasThisParam(*func)) {
            if (funcLike.TestAttr(Attribute::CONSTRUCTOR)) {
                // local! and local? ctor always allow exclave, even copy type
                if (auto mode = TypeManager::GetThisParamMode(*func); mode != Mode::NOT) {
                    return true;
                }
            }
            if (isNonCopyLocalFull(type.GetThisParamTy(*func))) {
                return true;
            }
        }
        return false;
    }

    void DiagExclaveOutsideFunc(const ExclaveExpr& expr)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_exclave_outside_function, expr);
    }

    void DiagExclaveInvalidFuncSignature(const Node& expr)
    {
        // either report on an exclave func, or on a exclave modifier of a func
        d.DiagnoseRefactor(DiagKindRefactor::sema_exclave_invalid_func_signature, expr);
    }

    /// Exclave is not allowed in spawn, the try/catch/handle parts of a try (incl. bare try-finally),
    /// main, static init, or finalizer.
    /// All sites are tracked on forbiddenContext (AST nodes); diagnose names are derived from the node.
    /// Returns true if a forbidden-context diagnostic was emitted (caller should skip signature check).
    bool CheckExclaveInForbiddenContext(const ASTContext& ctx, const ExclaveExpr& expr)
    {
        // if it's already in nested exclave, don't check to avoid 2 err message on once position.
        if (IsInExclaveExpr(ctx, expr)) {
            return false;
        }
        if (auto ctxNode = GetCurrentFrameForbiddenContext()) {
            DiagExclaveInForbiddenContext(expr, GetForbiddenContextName(*ctxNode));
            return true;
        }
        return false;
    }

    std::string_view GetForbiddenContextName(const ForbiddenContextEntry& entry)
    {
        const Node& node = *entry.node;
        if (auto func = DynamicCast<FuncDecl>(&node)) {
            if (func->IsFinalizer()) {
                return "finalizer";
            }
            if (func->TestAttr(Attribute::MAIN_ENTRY)) {
                return "main";
            }
            if (func->TestAttr(Attribute::CONSTRUCTOR) && func->TestAttr(Attribute::STATIC)) {
                return "static init";
            }
        } else if (Is<SpawnExpr>(&node)) {
            return "spawn expr";
        } else if (Is<TryExpr>(node)) {
            switch (entry.part) {
                case ForbiddenTryPart::CATCH_BLOCK:
                    return "catch block";
                case ForbiddenTryPart::HANDLE_BLOCK:
                    return "handle block";
                case ForbiddenTryPart::TRY_BLOCK:
                    return "try block";
                default:
                    CJC_ABORT();
            }
        }
        CJC_ABORT();
        return "";
    }

    void DiagExclaveInForbiddenContext(const ExclaveExpr& expr, std::string_view contextName)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_invalid_exclave, expr, std::string{contextName});
    }

    bool IsNonCopyLocalTy(ModalTy targetTy)
    {
        if (!Ty::IsTyCorrect(targetTy)) {
            return false;
        }
        return !type.IsCopyType(targetTy.Ty()) && targetTy.IsLocalType();
    }

    /// Check the whole body of local?/local! constructor must be in exclave expr.
    void CheckWholeBodyIsExclave(const FuncDecl& init)
    {
        if (!init.TestAttr(Attribute::CONSTRUCTOR) ||
            init.TestAnyAttr(Attribute::STATIC, Attribute::IS_BROKEN, Attribute::HAS_BROKEN)) {
            return;
        }
        if (HasModifier(init.modifiers, TokenKind::EXCLAVE)) {
            return;
        }
        auto& body = init.funcBody->body;
        auto initTy = type.GetThisParamTy(init);
        if (!body || !Ty::IsTyCorrect(initTy) || initTy.IsDataType()) {
            return;
        }
        if (body->body.size() == 1) {
            auto expr = DynamicCast<Expr>(body->body[0].get());
            if (expr && Is<ExclaveExpr>(UnwrapParenExpr(*expr))) {
                return;
            }
        }
        if (body->body.empty()) {
            DiagInitModalMustBeInExclave(*body, initTy);
        } else {
            DiagInitModalMustBeInExclave(*body->body[0], initTy);
        }
    }

    /// When the init has expr, use the first expr pos; otherwise use the body pos.
    void DiagInitModalMustBeInExclave(const Node& pos, ModalTy ty)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_init_modal_must_be_in_exclave, pos, ty.Mode().ToString());
    }

    /// Local of lvalue: for RefExpr the referenced var's local, or (implicit this) the ref target's receiver (this)
    /// type; for MemberAccess the referenced object's local (base expr type).
    Mode GetLvalueLocal(const ASTContext& ctx, const Expr* left)
    {
        if (auto ref = DynamicCast<RefExpr>(left)) {
            auto target = ref->GetTarget();
            if (auto vd = DynamicCast<VarDecl>(target);
                vd && HasModifier(vd->modifiers, TokenKind::DEMODE)) {
                return Mode::NOT;
            }
            if (target && target->IsMemberDecl()) {
                // Implicit this access: use receiver type
                if (auto fn = ScopeManager::GetCurSatisfiedSymbolUntilTopLevel(
                    ctx, ref->scopeName, [](const Symbol& sym) {
                    if (auto func = DynamicCast<FuncDecl>(sym.node)) {
                        return Is<InheritableDecl>(func->outerDecl);
                    }
                    return false;
                })) {
                    auto fd = StaticCast<FuncDecl>(fn->node);
                    if (fd->TestAttr(Attribute::STATIC)) {
                        return target->TyMode().local;
                    }
                    ModalTy thisTy = type.GetThisParamTy(*fd);
                    if (thisTy && Ty::IsTyCorrect(thisTy)) {
                        return thisTy.IsLocalType() ? thisTy.Mode().local : Mode::NOT;
                    }
                }
            }
            return left->GetTy().IsLocalType() ? left->TyMode().local : Mode::NOT;
        }
        if (auto ma = DynamicCast<MemberAccess>(left)) {
            if (auto vd = DynamicCast<VarDecl>(ma->GetTarget());
                vd && HasModifier(vd->modifiers, TokenKind::DEMODE)) {
                return Mode::NOT;
            }
            return ma->baseExpr->GetTy().IsLocalType() ? ma->baseExpr->TyMode().local : Mode::NOT;
        }
        // tuple or VArray member access
        if (auto sub = DynamicCast<SubscriptExpr>(left)) {
            return sub->baseExpr->TyMode().local;
        }
        CJC_ABORT();
        return {};
    }

    /// Only the current function's local? constructor or finalizer permits non-copy field assignment.
    bool IsInLocalQuestCtorOrAnyFinalizer() const
    {
        for (auto it = forbiddenContext.rbegin(); it != forbiddenContext.rend(); ++it) {
            if (!it->node->IsFuncLike()) {
                continue;
            }
            auto func = DynamicCast<FuncDecl>(it->node);
            return func && (func->IsFinalizer() || (func->TestAttr(Attribute::CONSTRUCTOR) &&
                !func->TestAttr(Attribute::STATIC) && type.HasThisParam(*func) &&
                type.GetThisParamMode(*func).local == Mode::HALF));
        }
        return false;
    }

    bool CanAssignFullLocal(DataTy target, DataTy source, bool targetExternal, bool sourceExternal) const
    {
        return targetExternal == sourceExternal && (!targetExternal || PreservesExternalLocal(source, target));
    }

    void CheckAssignExprRef(
        const ASTContext& ctx, const AssignExpr& assign, const Expr* left, Mode lLocal, Mode rLocal)
    {
        // When llocal is @~local, rlocal must be @~local
        if (lLocal == Mode::NOT) {
            if (rLocal != Mode::NOT) {
                DiagBadAssignment(assign, {left->DataTy(), lLocal}, assign.rightExpr->GetTy());
            }
            return;
        }
        // @local?: only member assignment to `this` in @local? ctor or finalizer is allowed.
        if (lLocal == Mode::HALF) {
            auto ref = StaticCast<RefExpr>(left);
            auto target = ref->GetTarget();
            if (!target || !target->IsMemberDecl()) {
                // Whole var assignment: a captured non copy @local? variable only accepts ~local values.
                if (rLocal != Mode::NOT && IsCapture(ctx, *left) && !type.IsCopyType(left->DataTy())) {
                    auto& right = *assign.rightExpr;
                    if (rLocal == Mode::FULL) {
                        DiagBadAssignment(assign, left->GetTy(), right.GetTy(), true, IsExternalLocal(ctx, right));
                    } else {
                        DiagBadAssignment(assign, left->GetTy(), right.GetTy());
                    }
                }
                return;
            }
            if (IsInLocalQuestCtorOrAnyFinalizer()) {
                return;
            }
            DiagBadAssigmentToLocalHalf(assign);
            return;
        }
        if (IsCapture(ctx, *left)) {
            if (lLocal != Mode::FULL && rLocal == Mode::NOT) {
                return;
            }
            DiagBadAssignment(assign, {left->DataTy(), lLocal}, assign.rightExpr->GetTy());
            return;
        }
        // @local!: external and internal values cannot be assigned to each other.
        auto& right = *assign.rightExpr;
        auto lext = IsExternalLocal(ctx, *left);
        auto rext = rLocal == Mode::FULL && IsExternalLocal(ctx, right);
        if (rLocal == Mode::FULL) {
            if (!CanAssignFullLocal(left->DataTy(), right.DataTy(), lext, rext)) {
                DiagBadAssignment(assign, left->GetTy(), right.GetTy(), lext, rext);
            }
        } else {
            DiagBadAssignment(assign, {left->DataTy(), lLocal}, right.GetTy());
        }
    }

    void CheckAssignExprMa(
        const ASTContext& ctx, const AssignExpr& assign, const Expr* left, Mode lLocal, Mode rLocal)
    {
        auto ma = StaticCast<MemberAccess>(left);
        // When llocal is @~local, rlocal must be @~local
        if (lLocal == Mode::NOT) {
            if (rLocal != Mode::NOT) {
                DiagBadAssignment(assign, {left->DataTy(), lLocal}, assign.rightExpr->GetTy());
            }
            return;
        }
        // @local?: member assignment is allowed only in @local? ctor or finalizer and the ref is this
        if (lLocal == Mode::HALF) {
            if (IsThisOrSuper(UnwrapParenExpr(*ma->baseExpr)) && IsInLocalQuestCtorOrAnyFinalizer()) {
                return;
            }
            DiagBadAssigmentToLocalHalf(assign);
            return;
        }
        // A Copyable value can be copied and boxed in the current local region.
        auto& right = *assign.rightExpr;
        auto lext = IsExternalLocal(ctx, *left);
        if (!lext && type.IsCopyType(right.DataTy())) {
            return;
        }
        // @local!: external and internal values cannot otherwise be assigned to each other.
        auto rext = rLocal == Mode::FULL && IsExternalLocal(ctx, right);
        if (rLocal == Mode::FULL && !CanAssignFullLocal(left->DataTy(), right.DataTy(), lext, rext)) {
            DiagBadAssignment(assign, left->GetTy(), right.GetTy(), lext, rext);
        } else if (rLocal != Mode::FULL) {
            DiagBadAssignment(assign, {left->DataTy(), lLocal}, right.GetTy());
        }
    }

    void CheckAssignExprSub(
        const ASTContext& ctx, const AssignExpr& assign, const Expr* left, Mode lLocal, Mode rLocal)
    {
        auto sub = StaticCast<SubscriptExpr>(left);
        if (!sub->IsVArrayAccess()) {
            return;
        }
        if (type.IsCopyType(StaticCast<VArrayTy>(sub->baseExpr->DataTy())->TyArg(0))) {
            return;
        }
        if (lLocal == Mode::HALF) {
            DiagBadAssigmentToLocalHalf(assign);
            return;
        }
        if (lLocal == Mode::NOT) {
            if (rLocal != Mode::NOT) {
                DiagBadAssignment(assign, {left->DataTy(), lLocal}, assign.rightExpr->GetTy());
            }
            return;
        }
        // @local!: external and internal values cannot be assigned to each other.
        auto& right = *assign.rightExpr;
        auto lext = IsExternalLocal(ctx, *left);
        auto rext = rLocal == Mode::FULL && IsExternalLocal(ctx, right);
        if (rLocal == Mode::FULL && !CanAssignFullLocal(left->DataTy(), right.DataTy(), lext, rext)) {
            DiagBadAssignment(assign, left->GetTy(), right.GetTy(), lext, rext);
        } else if (rLocal != Mode::FULL) {
            DiagBadAssignment(assign, {left->DataTy(), lLocal}, right.GetTy());
        }
    }

public:
    /// Check whether a local! array or tuple literal contains an external element that cannot be copied.
    bool HasExternalLiteralElement(const ASTContext& ctx, const Expr& expr, ModalTy targetTy)
    {
        if (auto paren = DynamicCast<ParenExpr>(&expr)) {
            return paren->expr && HasExternalLiteralElement(ctx, *paren->expr, targetTy);
        }
        if (expr.TyMode().local != Mode::FULL) {
            return false;
        }
        // The literal may be wrapped into an Option of the target type.
        auto target = targetTy.Ty();
        while (target && target->IsCoreOptionType()) {
            target = target->TyArg(0);
        }
        if (auto array = DynamicCast<ArrayLit>(&expr)) {
            return HasExternalArrayElement(ctx, *array, target);
        }
        if (auto tuple = DynamicCast<TupleLit>(&expr)) {
            return HasExternalTupleElement(ctx, *tuple, target);
        }
        return false;
    }

private:
    bool HasExternalArrayElement(const ASTContext& ctx, const ArrayLit& array, DataTy target)
    {
        DataTy elementTy = nullptr;
        if (auto arrayTy = DynamicCast<StructTy>(target); arrayTy && arrayTy->IsStructArray() &&
            !arrayTy->typeArgs.empty()) {
            elementTy = arrayTy->TyArg(0);
        } else if (auto varrayTy = DynamicCast<VArrayTy>(target); varrayTy && !varrayTy->typeArgs.empty()) {
            elementTy = varrayTy->TyArg(0);
        }
        if (elementTy && type.IsCopyType(elementTy)) {
            return false;
        }
        return std::any_of(array.children.begin(), array.children.end(), [this, &ctx](const auto& element) {
            return element->GetTy().IsCorrect() && element->TyMode().local == Mode::FULL &&
                IsExternalLocal(ctx, *element);
        });
    }

    bool HasExternalTupleElement(const ASTContext& ctx, const TupleLit& tuple, DataTy target)
    {
        // A literal boxed to Any has no target component types.
        auto tupleTy = DynamicCast<TupleTy>(target);
        if (tupleTy && tupleTy->typeArgs.size() != tuple.children.size()) {
            return false;
        }
        for (size_t i = 0; i < tuple.children.size(); ++i) {
            const auto& element = *tuple.children[i];
            if (element.GetTy().IsCorrect() && element.TyMode().local == Mode::FULL &&
                !(tupleTy && type.IsCopyType(tupleTy->TyArg(i))) &&
                IsExternalLocal(ctx, element)) {
                return true;
            }
        }
        return false;
    }

    void CheckAssignExpr(const ASTContext& ctx, const AssignExpr& assign)
    {
        if (assign.desugarExpr) {
            return;
        }
        auto right = assign.rightExpr.get();
        if (!right->GetTy().IsCorrect()) {
            return;
        }
        auto rLocal = right->TyMode().local != Mode::NOT ? right->TyMode().local : Mode::NOT;
        auto left = &UnwrapParenExpr(*assign.leftValue);
        if (!left->GetTy().IsCorrect() || Is<WildcardExpr>(left) || type.IsCopyType(left->DataTy())) {
            return;
        }
        auto lLocal = GetLvalueLocal(ctx, left);
        // Copyable values can be copied as non-local values; any boxing here allocates on the heap.
        if (lLocal == Mode::NOT && type.IsCopyType(right->DataTy())) {
            rLocal = Mode::NOT;
        }
        if (lLocal == Mode::FULL && HasExternalLiteralElement(ctx, *right, left->GetTy())) {
            DiagBadAssignment(assign, right->GetTy(), right->GetTy(), false, true);
        }
        if (Is<RefExpr>(left)) {
            CheckAssignExprRef(ctx, assign, left, lLocal, rLocal);
        } else if (Is<MemberAccess>(left)) {
            CheckAssignExprMa(ctx, assign, left, lLocal, rLocal);
        } else if (Is<SubscriptExpr>(left)) {
            CheckAssignExprSub(ctx, assign, left, lLocal, rLocal);
        }
    }

    bool IsCapture(const ASTContext& ctx, const Expr& expr)
    {
        auto ref = DynamicCast<RefExpr>(&UnwrapParenExpr(expr));
        if (!ref) {
            return false;
        }
        auto target = ref->GetTarget();
        if (target->TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC)) {
            return false;
        }
        auto defSite = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, target->scopeName);
        auto useSite = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, expr.scopeName);
        if (!defSite || !useSite) {
            return false;
        }
        return defSite->node != useSite->node;
    }

    DiagnosticBuilder DiagBadAssignment(const Node& position, ModalTy lTy, ModalTy rTy)
    {
        std::string arg1 = " " + rTy.Mode().LocalString();
        std::string arg2 = lTy.String();
        return d.DiagnoseRefactor(DiagKindRefactor::sema_bad_local_assignment, position, arg1, arg2);
    }

    DiagnosticBuilder DiagBadAssignment(
        const Node& position, ModalTy lTy, ModalTy rTy, bool lExternal, bool rExternal)
    {
        // Template is "cannot assign%s expression to expression of '%s' type":
        // arg1 describes the RHS value (leading space); arg2 is the LHS target type (no leading space).
        std::string arg1 = (rExternal ? " external " : " internal ") + rTy.Mode().LocalString();
        std::string arg2 = (lExternal ? "external " : "internal ") + lTy.String();
        auto diag = d.DiagnoseRefactor(DiagKindRefactor::sema_bad_local_assignment, position, arg1, arg2);
        if (lExternal && rExternal && lTy.Mode().local == Mode::FULL && type.IsSubtype(rTy.Ty(), lTy.Ty())) {
            if (lTy->IsCoreOptionType()) {
                diag.AddNote("implicitly wrapping the value in 'Some' creates an internal value in the current region");
            } else if (lTy->IsInterface()) {
                diag.AddNote("implicit interface boxing creates an internal value in the current region");
            }
        }
        return diag;
    }

    void DiagBadAssigmentToLocalHalf(const Node& position)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_bad_local_half_ma, position);
    }

    ModalInfo GetCommonInitThisMode(const InheritableDecl& decl)
    {
        std::set<ModalTy> initModalTys;
        for (auto member : decl.GetMemberDeclPtrs()) {
            if (member->TestAttr(Attribute::CONSTRUCTOR) && !member->TestAttr(Attribute::STATIC) &&
                !Is<PrimaryCtorDecl>(member)) {
                initModalTys.insert(type.GetThisParamTy(*StaticCast<FuncDecl>(member)));
            }
        }
        return JoinAndMeet::JoinMode(type, initModalTys);
    }

    void CheckFinalizerThisParam(const FuncDecl& func)
    {
        auto outerDecl = DynamicCast<InheritableDecl>(func.outerDecl);
        if (!outerDecl) {
            return;
        }
        auto commonMode = GetCommonInitThisMode(*outerDecl);
        auto finalizerMode = type.GetThisParamTy(func).Mode();
        if (commonMode.IsSubModal(finalizerMode)) {
            return;
        }
        d.DiagnoseRefactor(DiagKindRefactor::sema_finalizer_this_mode_mismatch, func, finalizerMode.LocalString(),
            commonMode.LocalString());
    }

    /// Any non-static member var with modal type (local type) is not allowed
    void CheckMemberVarModality(const InheritableDecl& decl)
    {
        for (auto member : decl.GetMemberDeclPtrs()) {
            if (auto var = DynamicCast<VarDecl>(member)) {
                CheckMemberVarModalType(*var);
            }
        }
    }

    /// When type has mixed local type init, the member var of non-copy type cannot have initializer
    void CheckMemberVarInitalizer(const InheritableDecl& decl)
    {
        for (auto member : decl.GetMemberDeclPtrs()) {
            if (auto var = DynamicCast<VarDecl>(member)) {
                if (!var->GetTy().IsCorrect() || var->TestAttr(Attribute::STATIC)) {
                    continue;
                }
                if (var->initializer && (!type.IsCopyType(var->DataTy()) &&
                    !HasModifier(var->modifiers, TokenKind::DEMODE))) {
                    DiagMemberVarInitalizerInMixedInit(*var, decl);
                }
            }
        }
    }

    void DiagMemberVarInitalizerInMixedInit(const VarDecl& var, const InheritableDecl& decl)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_member_var_initalizer_in_mixed_init, var, var.identifier.Val(),
            var.GetTy().String(), ASTKIND_TO_STR.at(decl.astKind));
    }

    bool HasMixedLocalTypeInit(const InheritableDecl& decl)
    {
        int lastUsedLocal{-1};
        for (auto member : decl.GetMemberDeclPtrs()) {
            if (member->TestAttr(Attribute::CONSTRUCTOR) && !member->TestAttr(Attribute::STATIC) &&
                !Is<PrimaryCtorDecl>(member)) {
                // primary ctor is already desugared
                auto fd = StaticCast<FuncDecl>(member);
                auto thisLocal = static_cast<int>(
                    type.HasThisParam(*fd) ? type.GetThisParamMode(*fd).local : Mode::NOT);
                if (lastUsedLocal == -1) {
                    lastUsedLocal = thisLocal;
                } else if (lastUsedLocal != thisLocal) {
                    return true;
                }
            }
        }
        return false;
    }

    void CheckMemberVarModalType(const VarDecl& var)
    {
        if (!var.GetTy().IsCorrect() || var.TestAttr(Attribute::STATIC)) {
            return;
        }
        // PropDecl allows modal on its type (modal overloading is expressed there), skip it.
        if (var.astKind == ASTKind::PROP_DECL) {
            return;
        }
        // member var with modal type is not allowed
        if (var.GetTy().IsLocalType()) {
            DiagMemberVarLocalModalType(var);
        }
    }

    void DiagMemberVarLocalModalType(const VarDecl& var)
    {
        // Use written type's position if available, otherwise use variable location
        if (var.type) {
            DiagExpectedDataType(*var.type, var.GetTy().String());
        } else {
            DiagExpectedDataType(var, var.GetTy().String());
        }
    }

    /// Check global var cannot have local type
    void CheckGlobalVarModalType(const VarDeclAbstract& var)
    {
        // PropDecl allows modal on its type; skip the local-type ban.
        if (var.astKind == ASTKind::PROP_DECL) {
            return;
        }
        if (var.TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC)) {
            if (var.GetTy().IsCorrect() && var.GetTy().IsLocalType()) {
                DiagGlobalVarLocalModalType(var);
            }
        }
    }

    /// Declaration-time initialization follows the same rule as assignment, but the initializer is
    /// evaluated in place, so a value it creates is fresh and never external.
    void CheckVarDeclInitializer(const ASTContext& ctx, const VarDeclAbstract& var)
    {
        // Member/global/static vars have their own rules for local types.
        if (var.initializer == nullptr || var.IsMemberDecl() ||
            var.TestAnyAttr(Attribute::GLOBAL, Attribute::STATIC)) {
            return;
        }
        if (var.TyMode().local != Mode::FULL || type.IsCopyType(var.DataTy())) {
            return;
        }
        auto& init = *var.initializer;
        if (!init.GetTy().IsCorrect() || init.GetTy().IsDataType()) {
            return;
        }
        if (HasExternalLiteralElement(ctx, init, var.GetTy())) {
            DiagBadAssignment(var, init.GetTy(), init.GetTy(), false, true);
        }
        // A local var is always internal, so the value must be internal as well.
        auto sourceExternal = init.TyMode().local != Mode::NOT && IsExternalLocal(ctx, init);
        if (init.TyMode().local != Mode::FULL ||
            !CanAssignFullLocal(var.DataTy(), init.DataTy(), false, sourceExternal)) {
            DiagBadAssignment(var, var.GetTy(), init.GetTy(), false, sourceExternal);
        }
    }

    static const Expr& UnwrapReturnedExpr(const Expr& expr)
    {
        auto returned = &UnwrapParenExpr(expr);
        while (returned->desugarExpr) {
            returned = returned->desugarExpr.get();
        }
        return *returned;
    }

    std::vector<const Expr*> CollectReturnedExpr(FuncBody& body)
    {
        if (!body.body || body.body->body.empty()) {
            return {};
        }
        std::vector<const Expr*> ret;
        Walker(&body, [&ret](auto n) {
            if (auto re = DynamicCast<ReturnExpr>(n)) {
                ret.push_back(&UnwrapReturnedExpr(*re->expr));
                return VisitAction::SKIP_CHILDREN;
            }
            if (n->IsFuncLike()) {
                return VisitAction::SKIP_CHILDREN;
            }
            return VisitAction::WALK_CHILDREN;
        }).Walk();
        const Expr* lastExpr = DynamicCast<Expr>(body.body->body.back().get());
        if (!lastExpr) { // last node may be a decl
            return ret;
        }
        lastExpr = &UnwrapReturnedExpr(*lastExpr);
        if (lastExpr->astKind == ASTKind::RETURN_EXPR) {
            return ret;
        }

        if (auto exclave = DynamicCast<ExclaveExpr>(lastExpr); exclave && !exclave->body->body.empty()) {
            lastExpr = DynamicCast<Expr>(exclave->body->body.back().get());
            if (!lastExpr) {
                return ret;
            }
            lastExpr = &UnwrapReturnedExpr(*lastExpr);
        }
        if (auto funcTy = DynamicCast<FuncTy>(body.DataTy())) {
            if (funcTy->retTy->IsUnit() || (body.funcDecl && body.funcDecl->TestAttr(Attribute::CONSTRUCTOR))) {
                // do not collect last expr if it is return type is Unit
                return ret;
            }
        }
        // or push the last expr
        ret.push_back(lastExpr);
        return ret;
    }

    bool IsInExclaveExpr(const ASTContext& ctx, const Node& node)
    {
        // An exclave belongs to its current function; nested functions and lambdas start a new region.
        if (ScopeManager::GetCurSatisfiedSymbol(ctx, node.scopeName,
            [](Symbol& sym) { return Is<ExclaveExpr>(sym.node); },
            [](Symbol& sym) { return sym.node->IsFuncLike(); })) {
            return true;
        }
        if (auto fun = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, node.scopeName)) {
            if (auto fd = DynamicCast<FuncDecl>(fun->node);
                fd && HasModifier(fd->modifiers, TokenKind::EXCLAVE)) {
                return true;
            }
        }
        return false;
    }

    void DiagBadLocalArg(const Node& pos, const std::string& paramKind = "parameter")
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_external_local_arg, pos, std::string{"@local!"}, paramKind);
    }

    void CheckExternalReceiver(const ASTContext& ctx, const Expr& receiver, ModalInfo paramMode)
    {
        if (paramMode.local == Mode::FULL && receiver.GetTy().IsCorrect() &&
            receiver.TyMode().local == Mode::FULL &&
            !type.IsCopyType(receiver.DataTy()) && IsExternalLocal(ctx, receiver)) {
            DiagBadLocalArg(receiver, "this parameter");
        }
    }

    void CheckReceiver(const ASTContext& ctx, const NameReferenceExpr& callee, ModalInfo paramMode)
    {
        if (paramMode.local != Mode::FULL) {
            return;
        }
        if (auto ma = DynamicCast<MemberAccess>(&callee)) {
            CheckExternalReceiver(ctx, *ma->baseExpr, paramMode);
            return;
        }
        auto owner = TypeCheckUtil::GetCurInheritableDecl(ctx, callee.scopeName);
        if (owner && owner->GetTy().IsCorrect() && type.IsCopyType(owner->DataTy())) {
            return;
        }
        if (TypeCheckUtil::GetCurThisModal(ctx, callee.scopeName).local == Mode::FULL &&
            !IsInExclaveExpr(ctx, callee)) {
            DiagBadLocalArg(callee, "this parameter");
        }
    }

    void CheckCallableReceiver(const ASTContext& ctx, const NameReferenceExpr& callee, const FuncDecl& func)
    {
        if (TypeManager::HasThisParam(func)) {
            auto thisType = TypeManager::GetThisParamTy(func);
            if (!type.IsCopyType(thisType.Ty())) {
                CheckReceiver(ctx, callee, thisType.Mode());
            }
        }
    }

    void CheckCallArgs(const ASTContext& ctx, const CallExpr& call)
    {
        auto funcTy = DynamicCast<FuncTy>(call.baseFunc->DataTy());
        if (!funcTy) {
            // Numeric alias casts retain call wrappers, and Nothing callees describe unreachable expressions.
            return;
        }
        const auto& paramTys = funcTy->paramTys;
        std::vector<Ptr<FuncArg>> args;
        if (call.desugarArgs) {
            args = *call.desugarArgs;
        } else {
            for (auto& arg : call.args) {
                args.push_back(arg.get());
            }
        }
        for (size_t i{0}; i < args.size(); ++i) {
            auto& arg = *args[i];
            if (i >= paramTys.size()) {
                continue;
            }
            auto paramMode = paramTys[i].Mode();
            if (call.resolvedFunction && call.resolvedFunction->TestAttr(Attribute::ENUM_CONSTRUCTOR)) {
                paramMode = call.TyMode();
            }
            if (paramMode.local == Mode::FULL && arg.expr && arg.expr->GetTy().IsCorrect() &&
                !type.IsCopyType(paramTys[i].Ty()) &&
                ((arg.expr->TyMode().local == Mode::FULL && IsExternalLocal(ctx, *arg.expr)))) {
                DiagBadLocalArg(*arg.expr);
            }
        }
    }

    void DiagInternalLocalReturn(const Expr& expr, ModalInfo targetMode)
    {
        auto kind = targetMode.local == Mode::FULL ? DiagKindRefactor::sema_internal_local_return :
            DiagKindRefactor::sema_internal_local_half_return;
        d.DiagnoseRefactor(kind, expr);
    }

    /// Non-copy external @local! arguments and receivers cannot be passed to @local! parameters.
    void CheckCallExpr(const ASTContext& ctx, const CallExpr& call)
    {
        if (auto inner = DynamicCast<CallExpr>(call.desugarExpr.get())) {
            CheckCallExpr(ctx, *inner);
            return;
        }
        if (!call.GetTy().IsCorrect()) {
            return;
        }
        CheckCallArgs(ctx, call);
        auto fd = call.resolvedFunction;
        // Constructors initialize a new receiver, so only their explicit arguments need checking.
        if (!fd || fd->TestAnyAttr(Attribute::CONSTRUCTOR, Attribute::ENUM_CONSTRUCTOR)) {
            return;
        }
        auto& base = TypeCheckUtil::UnwrapParenExpr(*call.baseFunc);
        if (auto callee = DynamicCast<NameReferenceExpr>(&base)) {
            CheckCallableReceiver(ctx, *callee, *fd);
        }
    }

    void DiagGlobalVarLocalModalType(const VarDeclAbstract& var)
    {
        // Use written type's position if available, otherwise use variable location
        if (var.type) {
            DiagExpectedDataType(*var.type, var.GetTy().String());
        } else {
            DiagExpectedDataType(var, var.GetTy().String());
        }
    }

    void DiagExpectedDataType(const Node& node, const std::string& typeStr)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_expected_data_type, node, typeStr);
    }

    bool InheritsCopyable(const InheritableDecl& id) const
    {
        for (auto& super : id.inheritedTypes) {
            if (super && super->GetTy().IsCorrect() && type.IsCopyInterfaceTy(super->DataTy())) {
                return true;
            }
        }
        return false;
    }

    /// Check field types when struct inherits Copyable (directly or via extend).
    void CheckCopyType(StructDecl& decl, const TypeSubst& subst = {})
    {
        for (auto member : decl.GetMemberDeclPtrs()) {
            if (auto var = DynamicCast<VarDecl>(member);
                var && !Is<PropDecl>(var) && !var->TestAttr(Attribute::STATIC)) {
                if (type.IsCopyType(type.GetInstantiatedTy(var->DataTy(), subst))) {
                    continue;
                }
                DiagCopyStructBadField(decl, *var);
            }
        }
    }

    void CheckExtendCopyable(ExtendDecl& ed)
    {
        if (!InheritsCopyable(ed) || !ed.extendedType || !ed.extendedType->GetTy().IsCorrect()) {
            return;
        }
        auto sd = DynamicCast<StructDecl>(Ty::GetDeclOfTy(ed.extendedType->GetTy()));
        if (!sd) {
            return;
        }
        // Avoid double-checking when the struct itself also declares `<: Copyable`.
        if (InheritsCopyable(*sd)) {
            return;
        }
        auto subst = TypeCheckUtil::GenerateTypeMapping(*sd, ed.extendedType->GetTy()->TyArgs());
        CheckCopyType(*sd, subst);
    }

    void DiagCopyStructBadField(const StructDecl& decl, const VarDecl& var)
    {
        d.DiagnoseRefactor(DiagKindRefactor::sema_copy_struct_bad_field, var, var.identifier.Val(),
            var.GetTy()->String(), decl.identifier.Val());
    }

    DiagnosticEngine& d;
    TypeManager& type;
    // FuncDecl/LambdaExpr: frame boundary (also forbidden if main/finalizer/static init).
    // SpawnExpr / TryExpr: nested sites; a TryExpr entry records which clause the walk is in
    // (a bare try-finally reports "try block"; finally itself is not pushed).
    std::vector<ForbiddenContextEntry> forbiddenContext;
};

ModalTypeChecker* TypeChecker::TypeCheckerImpl::NewModalTypeChecker()
{
    return new ModalTypeChecker(diag, typeManager);
}

void TypeChecker::TypeCheckerImpl::DeleteModalTypeChecker()
{
    delete modalTypeChecker;
}

bool TypeChecker::TypeCheckerImpl::IsExternalLocal(const ASTContext& ctx, const Expr& expr)
{
    return modalTypeChecker->IsExternalLocal(ctx, expr);
}

bool TypeChecker::TypeCheckerImpl::HasExternalLocalBranch(const ASTContext& ctx, const Expr& expr)
{
    return modalTypeChecker->HasExternalLocalBranch(ctx, expr);
}

// An external branch widens the result to @local?
ModalTy TypeChecker::TypeCheckerImpl::AdjustBranchResultMode(const ASTContext& ctx, const Expr& expr, ModalTy ty)
{
    if (ty.Mode().local == Mode::FULL && ci->invocation.globalOptions.enableLocalMode &&
        !typeManager.IsCopyType(ty.Ty()) && HasExternalLocalBranch(ctx, expr)) {
        return ty.With(ModalInfo{Mode::HALF});
    }
    return ty;
}

// The result of a branching expression normally takes the expected target type. But if all its value branches are copy
// values while the target is not, tagging the result with the target would label it as an internal @local! value, so
// the branches' joined type (still a copy type) is used instead.
ModalTy TypeChecker::TypeCheckerImpl::JoinCopyBranches(
    AST::ModalTy target, const std::set<AST::ModalTy>& branchTys, Ptr<AST::File> curFile)
{
    if (!ci->invocation.globalOptions.enableLocalMode || branchTys.empty() || typeManager.IsCopyType(target.Ty()) ||
        !std::all_of(branchTys.begin(), branchTys.end(),
            [this](const ModalTy& t) { return typeManager.IsCopyType(t.Ty()); })) {
        return target;
    }
    auto joinRes = JoinAndMeet(typeManager, branchTys, {}, &importManager, curFile).JoinAsVisibleTy();
    auto [optErrs, joinedTy] = JoinAndMeet::SetJoinedType(target, joinRes);
    return optErrs ? target : joinedTy;
}

void TypeChecker::TypeCheckerImpl::InferLiteralMode(const ASTContext& ctx, Expr& expr, ModalTy ty)
{
    expr.SetTy(ty);
    if (ci->invocation.globalOptions.enableLocalMode && ty.Mode().local == Mode::FULL &&
        modalTypeChecker->HasExternalLiteralElement(ctx, expr, ty)) {
        expr.SetTy(ty.With({Mode::HALF}));
    }
}

bool TypeChecker::TypeCheckerImpl::CheckLiteralMode(const ASTContext& ctx, Expr& expr, ModalTy ty)
{
    InferLiteralMode(ctx, expr, ty);
    if (expr.TyMode() == ty.Mode()) {
        return true;
    }
    Sema::DiagMismatchedTypes(diag, expr, ty);
    expr.SetTy({TypeManager::GetInvalidTy()});
    return false;
}

void TypeChecker::TypeCheckerImpl::CheckModalType(const ASTContext& ctx, Package& pkg)
{
    // All local mode checks are meaningless when the feature is disabled, skip for performance.
    if (!ci->invocation.globalOptions.enableLocalMode) {
        return;
    }
    modalTypeChecker->Check(ctx, pkg);
}

// The exclave body is checked against the enclosing function's return type by SynExclaveExpr, like `return`.
bool TypeChecker::TypeCheckerImpl::ChkExclaveExpr(ASTContext& ctx, ModalTy, ExclaveExpr& expr)
{
    return Ty::IsTyCorrect(SynExclaveExpr(ctx, expr));
}

void TypeChecker::TypeCheckerImpl::DiagExpectedDataType(const AST::Node& node)
{
    diag.DiagnoseRefactor(DiagKindRefactor::sema_expected_data_type, node, node.GetTy().String());
}

bool TypeChecker::TypeCheckerImpl::IsSpawnTaskBody(const ASTContext& ctx, const FuncBody& fb) const
{
    if (fb.funcDecl) {
        return false;
    }
    auto enclosing = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, fb.scopeName);
    if (!enclosing || !Is<LambdaExpr>(enclosing->node)) {
        return false;
    }
    // The task lambda is a scope gate, while the spawn itself is in the parent scope.
    auto scope = ScopeManagerApi::GetScopeNameWithoutTail(enclosing->scopeName);
    auto symbols = ctx.invertedIndex.scopeNameIndexes.find(scope);
    return symbols != ctx.invertedIndex.scopeNameIndexes.end() &&
        std::any_of(symbols->second.begin(), symbols->second.end(), [enclosing](const auto symbol) {
            auto spawn = DynamicCast<SpawnExpr>(symbol->node);
            return spawn && spawn->task.get() == enclosing->node;
        });
}

ModalTy TypeChecker::TypeCheckerImpl::SynExclaveExpr(ASTContext& ctx, ExclaveExpr& expr)
{
    // Target from enclosing function return type
    auto fb = TypeCheckUtil::GetCurFuncBody(ctx, expr.scopeName);
    auto funcBodyTy = fb ? DynamicCast<FuncTy>(fb->DataTy()) : nullptr;
    if (!fb || !funcBodyTy || IsSpawnTaskBody(ctx, *fb)) {
        SynBlock({ctx, SynPos::EXPR_ARG}, *expr.body);
        expr.SetTy(ModalTy{TypeManager::GetNothingTy()});
        return expr.GetTy();
    }

    auto target = funcBodyTy->retTy;
    if (!target.Ty() || target->kind == TypeKind::TYPE_QUEST) {
        SynBlock({ctx, SynPos::EXPR_ARG}, *expr.body);
        // Use body type instead of Nothing when it is correct and has no QuestTy/
        // IdealTy/IdealModal, so CalcFuncRetTyFromBody can infer the return type
        // when the enclosing function's return type is still QuestTy (being inferred).
        auto bodyTy = expr.body->GetTy();
        expr.SetTy(bodyTy.IsCorrect() && !bodyTy->HasQuestTy() && !bodyTy->HasIdealTy() && !bodyTy->HasIdealModal()
                ? bodyTy
                : ModalTy{TypeManager::GetNothingTy()});
        return expr.GetTy();
    }

    auto fun = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, expr.scopeName);
    if (auto func = fun && fun->node ? DynamicCast<FuncDecl>(fun->node) : nullptr;
        func && (func->TestAttr(Attribute::CONSTRUCTOR) || func->IsFinalizer())) {
        SynBlock({ctx, SynPos::EXPR_ARG}, *expr.body);
        expr.SetTy(ModalTy{TypeManager::GetNothingTy()});
        return expr.GetTy();
    }

    if (!ChkBlock(ctx, target, *expr.body)) {
        expr.SetTy({TypeManager::GetInvalidTy()});
        return expr.GetTy();
    }
    expr.SetTy(ModalTy{TypeManager::GetNothingTy()});
    return expr.GetTy();
}
} // namespace Cangjie
