// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements utility functions for TypeChecker.
 */

#include <algorithm>

#include "TypeCheckUtil.h"

#include "Diags.h"
#include "TypeCheckerImpl.h"

#include "cangjie/AST/Clone.h"
#include "cangjie/AST/Create.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/Utils.h"
#include "cangjie/Utils/ProfileRecorder.h"

namespace Cangjie {
using namespace AST;
using namespace Sema;
using namespace TypeCheckUtil;

namespace {
struct ConstructorDependency {
    Ptr<Node> site;
    Ptr<FuncBody> callee;
    bool fromField{false};
    Ptr<CallExpr> call{nullptr};
    Ptr<FuncParam> defaultParam{nullptr};
};

using ConstructorDependencies = std::vector<ConstructorDependency>;

// Follow only calls whose implementation is known in this compilation. Reading a function
// value (including a lambda stored in a field) does not execute its body.
Ptr<FuncBody> GetCalledBody(Expr& base)
{
    auto expr = &UnwrapParenExpr(base);
    std::unordered_set<Ptr<Decl>> aliases;
    while (auto var = DynamicCast<VarDecl*>(expr->GetTarget())) {
        if (var->isVar || !var->initializer || !aliases.emplace(var).second) {
            return nullptr;
        }
        expr = &UnwrapParenExpr(*var->initializer);
    }
    if (auto lambda = DynamicCast<LambdaExpr*>(expr)) {
        return lambda->funcBody.get();
    }
    auto func = DynamicCast<FuncDecl*>(expr->GetTarget());
    if (!func || !func->funcBody || func->TestAttr(Attribute::IMPORTED) || func->IsOpen()) {
        return nullptr;
    }
    return func->funcBody.get();
}

// Follow calls in executable bodies only. A throw in a protected block can be
// handled locally, but a throw in a handler or finally block can still escape.
bool MayThrowFromBody(Block& body, std::vector<Ptr<FuncBody>>& pending)
{
    std::unordered_set<Ptr<Node>> protectedBlocks;
    bool exits = false;
    Walker(&body, [&](Ptr<Node> node) {
        if (protectedBlocks.count(node) || node->astKind == ASTKind::FUNC_DECL ||
            node->astKind == ASTKind::LAMBDA_EXPR || node->astKind == ASTKind::ANNOTATION) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto attempt = DynamicCast<TryExpr*>(node); attempt && !attempt->catchBlocks.empty()) {
            protectedBlocks.emplace(attempt->tryBlock.get());
        }
        auto call = DynamicCast<CallExpr*>(node);
        if (node->astKind == ASTKind::THROW_EXPR || (call && call->GetTy() && call->GetTy()->IsNothing())) {
            exits = true;
            return VisitAction::STOP_NOW;
        }
        if (call && call->baseFunc) {
            if (auto callee = GetCalledBody(*call->baseFunc)) {
                pending.push_back(callee);
            }
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
    return exits;
}

bool MayExitThroughCall(CallExpr& call)
{
    if (call.GetTy() && call.GetTy()->IsNothing()) {
        return true;
    }
    std::vector<Ptr<FuncBody>> pending;
    if (call.baseFunc) {
        pending.push_back(GetCalledBody(*call.baseFunc));
    }
    std::unordered_set<Ptr<FuncBody>> visited;
    while (!pending.empty()) {
        auto callee = pending.back();
        pending.pop_back();
        if (callee && callee->body && visited.emplace(callee).second && MayThrowFromBody(*callee->body, pending)) {
            return true;
        }
    }
    return false;
}

bool MayExitBlock(Node& statement)
{
    bool exits = false;
    std::unordered_set<Ptr<Node>> nestedLoops;
    Walker(&statement, [&exits, &nestedLoops](Ptr<Node> node) {
        if (node->astKind == ASTKind::FUNC_DECL || node->astKind == ASTKind::LAMBDA_EXPR) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (node->IsLoopExpr()) {
            nestedLoops.emplace(node);
        }
        if (auto jump = DynamicCast<JumpExpr*>(node)) {
            // A jump consumed by a loop inside this statement cannot bypass the next statement.
            exits = !nestedLoops.count(jump->refLoop);
        } else if (auto call = DynamicCast<CallExpr*>(node)) {
            exits = MayExitThroughCall(*call);
        } else {
            exits = node->astKind == ASTKind::RETURN_EXPR || node->astKind == ASTKind::THROW_EXPR;
        }
        return exits ? VisitAction::STOP_NOW : VisitAction::WALK_CHILDREN;
    }).Walk();
    return exits;
}

// A call following a possible early exit is not on every path through the block.
void MarkConditionalTail(Block& block, std::unordered_set<Ptr<Node>>& conditional)
{
    bool mayExit = false;
    for (auto& statement : block.body) {
        if (mayExit) {
            conditional.emplace(statement.get());
            continue;
        }
        if (statement.get() == block.body.back().get()) {
            break;
        }
        mayExit = MayExitBlock(*statement);
    }
}

// A factory can select different constructors for different inputs. For indirect cycles,
// follow the condition or selector itself, but do not assume a particular branch runs.
bool IsConditionalCallSite(Node& node, std::unordered_set<Ptr<Node>>& conditional)
{
    if (conditional.erase(&node) || node.astKind == ASTKind::MATCH_CASE || node.astKind == ASTKind::MATCH_CASE_OTHER) {
        return true;
    }
    if (auto block = DynamicCast<Block*>(&node)) {
        MarkConditionalTail(*block, conditional);
    } else if (auto attempt = DynamicCast<TryExpr*>(&node)) {
        for (auto& handler : attempt->catchBlocks) {
            conditional.emplace(handler.get());
        }
    } else if (auto branch = DynamicCast<IfExpr*>(&node)) {
        conditional.emplace(branch->thenBody.get());
        conditional.emplace(branch->elseBody.get());
    } else if (auto loop = DynamicCast<WhileExpr*>(&node)) {
        conditional.emplace(loop->body.get());
    } else if (auto forIn = DynamicCast<ForInExpr*>(&node)) {
        conditional.emplace(forIn->patternGuard.get());
        conditional.emplace(forIn->body.get());
    } else if (auto binary = DynamicCast<BinaryExpr*>(&node)) {
        if (binary->op == TokenKind::AND || binary->op == TokenKind::OR || binary->op == TokenKind::COALESCING) {
            conditional.emplace(binary->rightExpr.get());
        }
    }
    return false;
}

// Skip a static call when its receiver is a type parameter (T.hook()), or when an
// unqualified hook() in an open type can resolve to a subtype's redefinition.
// A call qualified by a concrete type (Base.hook()) keeps its declared target.
bool HasUncertainStaticTarget(const Node& site, Ptr<Decl> owner)
{
    auto target = site.GetTarget();
    if (!target || !target->TestAttr(Attribute::STATIC)) {
        return false;
    }
    if (auto access = DynamicCast<const MemberAccess*>(&site)) {
        auto base = access->baseExpr->GetTy();
        return base && base->IsGeneric();
    }
    return owner && owner->IsOpen() && target->outerDecl && target->outerDecl->IsOpen();
}

bool CallsParameter(FuncBody& body, const FuncParam& param)
{
    bool called = false;
    std::unordered_set<Ptr<Node>> conditional;
    Walker(body.body.get(), [&conditional, &param, &called](Ptr<Node> node) {
        if (node->astKind == ASTKind::LAMBDA_EXPR || node->astKind == ASTKind::FUNC_DECL ||
            node->astKind == ASTKind::ANNOTATION || IsConditionalCallSite(*node, conditional)) {
            return VisitAction::SKIP_CHILDREN;
        }
        auto call = DynamicCast<CallExpr*>(node);
        if (call && call->baseFunc && UnwrapParenExpr(*call->baseFunc).GetTarget() == &param) {
            called = true;
            return VisitAction::STOP_NOW;
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
    return called;
}

// Resolve callbacks at the call site. A cached callee body can have different lambda
// arguments at each use, and merely storing a closure does not execute it.
void CollectCallDependencies(ConstructorDependencies& calls, const ConstructorDependency& edge, bool directOnly)
{
    calls.push_back(edge);
    if (directOnly) {
        return;
    }
    auto& body = *edge.callee;
    auto& call = *edge.call;
    if (!body.body || body.paramLists.empty()) {
        return;
    }
    auto& params = body.paramLists.front()->params;
    for (size_t i = 0; i < params.size(); ++i) {
        auto arg = call.desugarArgs && i < call.desugarArgs->size() ? (*call.desugarArgs)[i] :
            (i < call.args.size() ? call.args[i].get() : nullptr);
        if (!arg || !arg->expr) {
            continue;
        }
        auto& expr = UnwrapParenExpr(*arg->expr);
        if (expr.astKind != ASTKind::LAMBDA_EXPR && expr.astKind != ASTKind::REF_EXPR) {
            continue;
        }
        auto callback = GetCalledBody(expr);
        if (callback && CallsParameter(body, *params[i])) {
            calls.push_back({&expr, callback, edge.fromField, nullptr, edge.defaultParam});
        }
    }
}

Ptr<FuncBody> GetPropertyDependency(Node& site, Ptr<Decl> owner)
{
    auto prop = DynamicCast<PropDecl*>(site.GetTarget());
    if (!prop || prop->TestAttr(Attribute::IMPORTED) || HasUncertainStaticTarget(site, owner)) {
        return nullptr;
    }
    // An overridable property may dispatch to a different implementation at runtime.
    if (prop->IsOpen()) {
        return nullptr;
    }
    auto accessor = GetUsableAccessorForProperty(*prop, !site.TestAttr(Attribute::LEFT_VALUE));
    return accessor ? accessor->funcBody.get() : nullptr;
}

void CollectConstructorCalls(Node& root, ConstructorDependencies& calls, bool fromField, bool directOnly,
    Ptr<FuncParam> param = nullptr, Ptr<Decl> owner = nullptr)
{
    std::unordered_set<Ptr<Node>> conditional;
    auto visit = [directOnly, &conditional, &calls, fromField, param, owner](Ptr<Node> node) {
        if (!directOnly && IsConditionalCallSite(*node, conditional)) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (node->astKind == ASTKind::LAMBDA_EXPR || node->astKind == ASTKind::FUNC_DECL ||
            node->astKind == ASTKind::ANNOTATION) {
            return VisitAction::SKIP_CHILDREN;
        }
        if (auto call = DynamicCast<CallExpr*>(node); call && call->baseFunc) {
            auto& base = UnwrapParenExpr(*call->baseFunc);
            if (auto callee = GetCalledBody(base); callee && !HasUncertainStaticTarget(base, owner)) {
                ConstructorDependency edge{&base, callee, fromField, call, param};
                CollectCallDependencies(calls, edge, directOnly);
            }
        } else if (auto accessor = GetPropertyDependency(*node, owner)) {
            calls.push_back({node, accessor, fromField, nullptr, param});
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(&root, visit).Walk();
}

bool IsConstructorBody(const FuncBody& body)
{
    return body.funcDecl && IsInstanceConstructor(*body.funcDecl);
}

bool UsesDefaultArgument(const CallExpr& call, const FuncParam& param)
{
    return std::none_of(call.args.begin(), call.args.end(), [&param](const auto& arg) {
        return arg->name == param.identifier;
    });
}

// Default expressions of helpers run at the call site. Keep the cached helper body
// independent of omitted arguments, including when one default calls another helper.
void CollectHelperDefaults(ConstructorDependencies& calls)
{
    std::set<std::pair<Ptr<FuncParam>, Ptr<FuncParam>>> expanded;
    for (size_t i = 0; i < calls.size(); ++i) {
        // CollectConstructorCalls may grow the worklist.
        const auto edge = calls[i];
        auto& body = *edge.callee;
        if (!edge.call || IsConstructorBody(body) || body.paramLists.empty()) {
            continue;
        }
        for (auto& param : body.paramLists.front()->params) {
            if (!param->assignment || !UsesDefaultArgument(*edge.call, *param) ||
                !expanded.emplace(param.get(), edge.defaultParam).second) {
                continue;
            }
            CollectConstructorCalls(*param->assignment, calls, edge.fromField, false, edge.defaultParam,
                body.funcDecl ? body.funcDecl->outerDecl : nullptr);
        }
    }
}

struct RecursiveCtorCtx {
    std::unordered_map<Ptr<FuncBody>, ConstructorDependencies> dependencies;
    std::unordered_map<Ptr<Decl>, ConstructorDependencies> fields;
    std::unordered_set<Ptr<FuncBody>> finished;
    bool directOnly{false};
    bool hasIndirectCall{false};

    const ConstructorDependencies& GetFieldCalls(Decl& type)
    {
        auto [it, inserted] = fields.try_emplace(&type);
        if (inserted) {
            for (auto& member : type.GetMemberDecls()) {
                auto var = DynamicCast<VarDecl*>(member.get());
                if (var && !var->TestAttr(Attribute::STATIC) && var->initializer) {
                    CollectConstructorCalls(*var->initializer, it->second, true, directOnly, nullptr, &type);
                }
            }
        }
        return it->second;
    }

    void CollectDefaultCalls(FuncBody& body, ConstructorDependencies& calls) const
    {
        for (auto& list : body.paramLists) {
            for (auto& param : list->params) {
                if (param->assignment) {
                    CollectConstructorCalls(*param->assignment, calls, false, directOnly, param.get(),
                        body.funcDecl ? body.funcDecl->outerDecl : nullptr);
                }
            }
        }
    }

    const ConstructorDependencies& GetCalls(FuncBody& body)
    {
        auto [it, inserted] = dependencies.try_emplace(&body);
        if (!inserted) {
            return it->second;
        }
        if (IsConstructorBody(body) && body.funcDecl->outerDecl) {
            it->second = GetFieldCalls(*body.funcDecl->outerDecl);
        }
        // Preserve the original direct-constructor check. For indirect paths, keep the
        // parameter on each dependency so that explicit arguments can bypass its default.
        if (directOnly && IsConstructorBody(body)) {
            CollectConstructorCalls(body, it->second, false, directOnly);
        } else if (body.body) {
            CollectConstructorCalls(*body.body, it->second, false, directOnly, nullptr,
                body.funcDecl ? body.funcDecl->outerDecl : nullptr);
            if (IsConstructorBody(body)) {
                CollectDefaultCalls(body, it->second);
            }
            CollectHelperDefaults(it->second);
        }
        return it->second;
    }
};

struct ConstructorFrame {
    Ptr<FuncBody> body;
    const ConstructorDependencies& calls;
    size_t next{0};
};

// A recursive helper is legal unless the cycle itself contains a constructor.
std::vector<Ptr<const Node>> GetConstructorCycle(const std::vector<ConstructorFrame>& stack, size_t start)
{
    std::vector<Ptr<const Node>> path;
    bool hasConstructor = false;
    for (size_t i = start; i < stack.size(); ++i) {
        const auto& frame = stack[i];
        auto param = frame.calls[frame.next - 1].defaultParam;
        const auto& caller = i == start ? stack.back() : stack[i - 1];
        auto call = caller.calls[caller.next - 1].call;
        if (param && (!call || !UsesDefaultArgument(*call, *param))) {
            return {};
        }
        if (IsConstructorBody(*frame.body)) {
            hasConstructor = true;
            path.emplace_back(frame.body->funcDecl);
        }
        path.emplace_back(frame.calls[frame.next - 1].site);
    }
    if (!hasConstructor) {
        return {};
    }
    // Preserve the diagnostic location of a field initializer preceding its constructor.
    const auto& first = stack[start];
    const auto& edge = first.calls[first.next - 1];
    if (IsConstructorBody(*first.body) && edge.fromField &&
        (first.body->funcDecl->TestAttr(Attribute::COMPILER_ADD) || edge.site->begin < first.body->funcDecl->begin)) {
        std::rotate(path.begin(), path.begin() + 1, path.end());
    }
    path.push_back(path.front());
    return path;
}

std::vector<Ptr<const Node>> FindConstructorCycle(RecursiveCtorCtx& ctx, FuncBody& root)
{
    std::unordered_map<Ptr<FuncBody>, size_t> active;
    std::unordered_set<Ptr<FuncBody>> visited;
    std::vector<ConstructorFrame> stack;
    auto enter = [&active, &stack, &visited, &ctx](FuncBody& body) {
        active.emplace(&body, stack.size());
        visited.emplace(&body);
        stack.push_back({&body, ctx.GetCalls(body)});
    };
    enter(root);
    bool recursiveHelper = false;
    while (!stack.empty()) {
        auto& frame = stack.back();
        if (frame.next == frame.calls.size()) {
            active.erase(frame.body);
            if (!recursiveHelper) {
                ctx.finished.emplace(frame.body);
            }
            stack.pop_back();
            continue;
        }
        auto next = frame.calls[frame.next++].callee;
        if (ctx.directOnly && !IsConstructorBody(*next)) {
            ctx.hasIndirectCall = true;
            continue;
        }
        if (auto it = active.find(next); it != active.end()) {
            auto cycle = GetConstructorCycle(stack, it->second);
            if (!cycle.empty()) {
                ctx.finished.insert(visited.begin(), visited.end());
                return cycle;
            }
            // A later constructor may enter the same recursive group at a different member.
            recursiveHelper = true;
        } else if (!ctx.finished.count(next) && !visited.count(next)) {
            enter(*next);
        }
    }
    return {};
}

Range MakeRangeForRecursiveConstructorCall(const Node& node)
{
    if (node.astKind == ASTKind::FUNC_DECL) {
        return MakeRangeForDeclIdentifier(StaticCast<const FuncDecl&>(node));
    } else {
        return MakeRange(node.begin, node.end);
    }
}

void DiagRecursiveConstructorCall(DiagnosticEngine& diag, const std::vector<Ptr<const Node>>& path)
{
    CJC_ASSERT(!path.empty());
    // The head of the cycle is the same as the last one in path.
    const Node& head = *path.back();
    auto builder = diag.DiagnoseRefactor(
        DiagKindRefactor::sema_recursive_constructor_call, head, MakeRangeForRecursiveConstructorCall(head));
    auto iter = std::find(path.cbegin(), path.cend(), path.back());
    // Skip the head of the cycle, which is the same as the error message.
    ++iter;
    for (; iter != path.cend(); ++iter) {
        CJC_NULLPTR_CHECK(*iter);
        const Node& node = **iter;
        // We should skip the compiler added `super`.
        // But keep in mind that `super` in primary constructors also have the `COMPILER_ADD` attribute.
        // We use the position to distinguish these situations.
        if (node.astKind == ASTKind::REF_EXPR && node.TestAttr(Attribute::COMPILER_ADD) &&
            StaticCast<const RefExpr&>(node).isSuper) {
            // Only `init` depends on `super`.
            const FuncDecl& init = StaticCast<const FuncDecl&>(**(iter - 1));
            CJC_NULLPTR_CHECK(init.funcBody);
            if (init.funcBody->begin == node.begin) {
                continue;
            }
        }
        builder.AddNote(node, MakeRangeForRecursiveConstructorCall(node), "depends on");
    }
}
} // namespace

// desugar primary ctor before cjmp customDef merging
void TypeChecker::TypeCheckerImpl::CheckPrimaryCtorBeforeMerge(Node &root)
{
    Utils::ProfileRecorder recorder("PrepareTypeCheck", "CheckPrimaryCtorBeforeMerge");
    // Create by cjogen is not need to add default construct.
    if (root.TestAttr(Attribute::TOOL_ADD)) {
        return;
    }
    Walker walkerPackage(&root, [this](Ptr<Node> node) -> VisitAction {
        if (node->astKind == ASTKind::FILE) {
            auto file = StaticAs<ASTKind::FILE>(node);
            for (auto &decl : file->decls) {
                if (decl->astKind == ASTKind::CLASS_DECL || decl->astKind == ASTKind::STRUCT_DECL) {
                    CheckPrimaryCtorForClassOrStruct(StaticCast<InheritableDecl>(*decl));
                }
            }
            return VisitAction::SKIP_CHILDREN;
        }
        return VisitAction::WALK_CHILDREN;
    });
    walkerPackage.Walk();
}

void TypeChecker::TypeCheckerImpl::AddDefaultFunction(Node& root)
{
    // Create by cjogen is not need to add default construct.
    if (root.TestAttr(Attribute::TOOL_ADD)) {
        return;
    }
    Walker walkerPackage(&root, [this](Ptr<Node> node) -> VisitAction {
        if (node && node->astKind == ASTKind::FILE) {
            auto file = StaticAs<ASTKind::FILE>(node);
            CheckDefaultParamFuncsEntry(*file);
            return VisitAction::SKIP_CHILDREN;
        }
        return VisitAction::WALK_CHILDREN;
    });
    walkerPackage.Walk();
}

namespace {
void SetCtorFuncPosition(Decl& decl, FuncDecl& initFunc)
{
    if (initFunc.TestAttr(Attribute::STATIC)) {
        // Do not set ctor position for static constructor here.
        return;
    }
    std::vector<OwnedPtr<Decl>>& decls = (decl.astKind == ASTKind::STRUCT_DECL)
        ? StaticAs<ASTKind::STRUCT_DECL>(&decl)->body->decls
        : StaticAs<ASTKind::CLASS_DECL>(&decl)->body->decls;
    for (auto it = decls.rbegin(); it != decls.rend(); ++it) {
        if ((*it)->astKind != ASTKind::VAR_DECL || (*it)->TestAttr(Attribute::STATIC)) {
            continue;
        }
        // Find last instance vardecl.
        initFunc.begin = (*it)->begin;
        break;
    }
    initFunc.begin.fileID = decl.begin.fileID;
}

bool HasRecompilingMemberVar(const std::vector<OwnedPtr<Decl>>& members, bool isStatic)
{
    std::vector<Ptr<Decl>> variables;
    for (auto& it : std::as_const(members)) {
        if (it->astKind == ASTKind::VAR_DECL && it->TestAttr(Attribute::STATIC) == isStatic) {
            (void)variables.emplace_back(it.get());
        }
    }
    return variables.empty() ||
        std::any_of(variables.cbegin(), variables.cend(), [](auto it) { return it->toBeCompiled; });
}
} // namespace

OwnedPtr<FuncDecl> TypeCheckUtil::CreateDefaultCtor(InheritableDecl& decl, bool isStatic)
{
    OwnedPtr<FuncBody> funcBody = MakeOwnedNode<FuncBody>();
    CopyFileID(funcBody.get(), &decl);
    funcBody->body = MakeOwnedNode<Block>();
    CopyFileID(funcBody->body.get(), &decl);
    auto funcParamList = MakeOwnedNode<FuncParamList>();
    CopyFileID(funcParamList.get(), &decl);
    funcBody->paramLists.push_back(std::move(funcParamList));
    OwnedPtr<FuncDecl> initFunc = MakeOwnedNode<FuncDecl>();
    CopyFileID(initFunc.get(), &decl);
    initFunc->funcBody = std::move(funcBody);
    initFunc->funcBody->funcDecl = initFunc.get();
    initFunc->identifier = "init";
    initFunc->identifier.SetFileID(decl.begin.fileID);
    initFunc->begin = decl.identifier.Begin();                    // Set function postion to declare's line.
    initFunc->end = initFunc->begin + decl.identifier.Length(); // Set function end postion to end of declare name.
    initFunc->funcBody->begin = initFunc->begin;
    initFunc->funcBody->end = initFunc->end;
    initFunc->outerDecl = &decl;
    initFunc->EnableAttr(Attribute::IMPLICIT_ADD);
    initFunc->toBeCompiled = HasRecompilingMemberVar(decl.GetMemberDecls(), isStatic);
    if (isStatic) {
        // Static init is always 'private'.
        initFunc->EnableAttr(Attribute::STATIC, Attribute::PRIVATE);
    } else {
        initFunc->EnableAttr(Attribute::PUBLIC);
    }
    SetCtorFuncPosition(decl, *initFunc); // If member exists, set function position to member's line.
    initFunc->EnableAttr(Attribute::CONSTRUCTOR, Attribute::COMPILER_ADD);
    if (decl.astKind == ASTKind::STRUCT_DECL) {
        auto structDecl = StaticAs<ASTKind::STRUCT_DECL>(&decl);
        initFunc->funcBody->parentStruct = structDecl;
    } else if (decl.astKind == ASTKind::CLASS_DECL) {
        auto classDecl = StaticAs<ASTKind::CLASS_DECL>(&decl);
        initFunc->funcBody->parentClassLike = classDecl;
    }
    return initFunc;
}

Ptr<FuncBody> TypeCheckUtil::GetFuncBody(AST::Node& funcLike)
{
    if (auto fd = AST::As<ASTKind::FUNC_DECL>(&funcLike); fd) {
        return fd->funcBody.get();
    }
    if (auto le = AST::As<ASTKind::LAMBDA_EXPR>(&funcLike); le) {
        return le->funcBody.get();
    }
    if (auto md = AST::As<ASTKind::MACRO_DECL>(&funcLike); md) {
        return md->desugarDecl->funcBody.get();
    }
    if (auto pcd = AST::As<ASTKind::PRIMARY_CTOR_DECL>(&funcLike); pcd) {
        return pcd->funcBody.get();
    }
    return nullptr;
}

Ptr<FuncBody> TypeCheckUtil::GetCurFuncBody(const ASTContext& ctx, const std::string& scopeName)
{
    auto sym = ScopeManager::GetCurSymbolByKind(SymbolKind::FUNC_LIKE, ctx, scopeName);
    if (sym && sym->node) {
        return GetFuncBody(*sym->node);
    }
    return nullptr;
}

// if there is no default constructor, insert one.
// NOTICE: it will change AST Node!
void TypeChecker::TypeCheckerImpl::AddDefaultCtor(InheritableDecl& decl) const
{
    if (decl.astKind != ASTKind::STRUCT_DECL && decl.astKind != ASTKind::CLASS_DECL) {
        return;
    }

    // Do not add default constructor to Objective-C mirrors / handle wrapper / registry companion declarations
    // because it requires explicitly added one
    if (decl.TestAnyAttr(Attribute::OBJ_C_FOREIGN, Attribute::OBJ_C_FOREIGN_INTERFACE_HANDLE_WRAPPER,
            Attribute::OBJ_C_EXPORT_REGISTRY_COMPANION)) {
        return;
    }

    // Do not add default constructor to Java mirrors / registry companion / mirror wrapper declarations
    // because it requires explicitly added one.
    {
        using namespace Interop::Java;
        if (decl.IsJavaForeign() || IsImplRegistryCompanion(decl) || IsSyntheticMirrorWrapper(decl)) {
            return;
        }
    }

    // Do not add default constructor to common class(struct) because
    // it requires explicitly added one
    // Do not add default constructor to specific class(struct) because it
    // always has one in common class(struct) due to above requirement
    if (decl.astKind == ASTKind::STRUCT_DECL) {
        auto structDecl = StaticAs<ASTKind::STRUCT_DECL>(&decl);
        if (!structDecl->TestAnyAttr(Attribute::COMMON)) {
            structDecl->body->decls.push_back(CreateDefaultCtor(decl));
        }
    } else if (decl.astKind == ASTKind::CLASS_DECL) {
        auto classDecl = StaticAs<ASTKind::CLASS_DECL>(&decl);
        if (!classDecl->TestAttr(Attribute::COMMON)) {
            classDecl->body->decls.push_back(CreateDefaultCtor(decl));
        }
    }
}

void TypeChecker::TypeCheckerImpl::AddDefaultSuperCall(const FuncBody& funcBody) const
{
    bool hasSuper = false;
    Walker(funcBody.body.get(), [&hasSuper](auto node) {
        if (auto re = DynamicCast<RefExpr*>(node); re && re->isSuper && re->isBaseFunc) {
            hasSuper = true;
            return VisitAction::STOP_NOW;
        } else if (node->astKind == ASTKind::FUNC_BODY) {
            return VisitAction::SKIP_CHILDREN;
        }
        return VisitAction::WALK_CHILDREN;
    }).Walk();
    if (hasSuper) {
        return; // If the funcbody already contains 'super' expression, do not add super call.
    }
    OwnedPtr<CallExpr> superCall = MakeOwned<CallExpr>();
    CopyBasicInfo(&funcBody, superCall.get());
    auto superExpr = CreateRefExpr("super");
    superExpr->isSuper = true;
    superExpr->isAlone = false;
    superCall->baseFunc = std::move(superExpr);
    CopyBasicInfo(&funcBody, superCall->baseFunc.get());
    superCall->EnableAttr(Attribute::COMPILER_ADD);
    if (funcBody.body) {
        // Check if init has this @local! or this @local? and whole body is exclave
        bool shouldInsertIntoExclave = false;
        Ptr<ExclaveExpr> exclave = nullptr;
        if (!funcBody.body->body.empty()) {
            if (auto expr = DynamicCast<Expr>(funcBody.body->body[0].get())) {
                exclave = DynamicCast<ExclaveExpr>(&UnwrapParenExpr(*expr));
            }
        }
        if (exclave) {
            // cannot use thisParam ty, Ty has not been deduced yet
            auto& thisParam = funcBody.paramLists[0]->thisParam;
            if (thisParam && thisParam->modal.ToModalInfo() != Mode::NOT) {
                shouldInsertIntoExclave = true;
            }
        }

        if (shouldInsertIntoExclave) {
            // Insert into the first line of the exclave body
            if (exclave->body) {
                superCall->begin = exclave->body->leftCurlPos;
                superCall->end = exclave->body->rightCurlPos;
            }
            exclave->body->body.insert(exclave->body->body.begin(), std::move(superCall));
        } else {
            // Original behavior: insert at beginning of function body
            if (funcBody.body->body.empty()) {
                superCall->begin = funcBody.begin;
            }
            funcBody.body->body.insert(funcBody.body->body.begin(), std::move(superCall));
        }
    }
}

void TypeChecker::TypeCheckerImpl::GetTypeArgsOfType(Ptr<Type> type, std::vector<Ptr<Type>>& params)
{
    if (type == nullptr) {
        return;
    }
    params.push_back(type);
    switch (type->astKind) {
        case ASTKind::REF_TYPE: {
            auto ty = StaticAs<ASTKind::REF_TYPE>(type);
            std::for_each(ty->typeArguments.begin(), ty->typeArguments.end(),
                [this, &params](auto& p) { GetTypeArgsOfType(p.get(), params); });
            break;
        }
        case ASTKind::QUALIFIED_TYPE: {
            auto ty = StaticAs<ASTKind::QUALIFIED_TYPE>(type);
            std::for_each(ty->typeArguments.begin(), ty->typeArguments.end(),
                [this, &params](auto& p) { GetTypeArgsOfType(p.get(), params); });
            break;
        }
        case ASTKind::PAREN_TYPE: {
            auto ty = StaticAs<ASTKind::PAREN_TYPE>(type);
            GetTypeArgsOfType(ty->type.get(), params);
            break;
        }
        case ASTKind::TUPLE_TYPE: {
            auto ty = StaticAs<ASTKind::TUPLE_TYPE>(type);
            std::for_each(ty->fieldTypes.begin(), ty->fieldTypes.end(),
                [this, &params](auto& p) { GetTypeArgsOfType(p.get(), params); });
            break;
        }
        case ASTKind::FUNC_TYPE: {
            auto ty = StaticAs<ASTKind::FUNC_TYPE>(type);
            std::for_each(ty->paramTypes.begin(), ty->paramTypes.end(),
                [this, &params](auto& p) { GetTypeArgsOfType(p.get(), params); });
            GetTypeArgsOfType(ty->retType.get(), params);
            break;
        }
        case ASTKind::OPTION_TYPE: {
            auto ty = StaticAs<ASTKind::OPTION_TYPE>(type);
            GetTypeArgsOfType(ty->desugarType.get(), params);
            break;
        }
        case ASTKind::VARRAY_TYPE: {
            auto ty = StaticCast<VArrayType>(type);
            GetTypeArgsOfType(ty->typeArgument.get(), params);
            break;
        }
        default:
            break;
    }
}

void TypeChecker::TypeCheckerImpl::CheckRecursiveConstructorCall(const std::vector<OwnedPtr<Decl>>& decls)
{
    // Preserve declaration-order diagnostics for direct cycles. Bodies of other functions
    // (including top-level functions in another file) may not have been resolved yet.
    RecursiveCtorCtx ctx;
    ctx.directOnly = true;
    for (auto& member : decls) {
        auto init = DynamicCast<FuncDecl*>(member.get());
        if (!init || !IsInstanceConstructor(*init) || !init->funcBody) {
            continue;
        }
        ctx.hasIndirectCall = false;
        auto cycle = FindConstructorCycle(ctx, *init->funcBody);
        if (!cycle.empty()) {
            DiagRecursiveConstructorCall(diag, cycle);
            return;
        }
        if (ctx.hasIndirectCall) {
            pendingConstructorCalls.emplace_back(init->funcBody.get());
        }
    }
}

void TypeChecker::TypeCheckerImpl::CheckPendingConstructorCalls()
{
    RecursiveCtorCtx ctx;
    for (auto body : pendingConstructorCalls) {
        if (ctx.finished.count(body)) {
            continue;
        }
        auto cycle = FindConstructorCycle(ctx, *body);
        if (!cycle.empty()) {
            DiagRecursiveConstructorCall(diag, cycle);
        }
    }
    pendingConstructorCalls.clear();
}

bool TypeChecker::TypeCheckerImpl::IsDeprecatedStrict(const Ptr<Decl> decl) const
{
    for (auto& anno: decl->annotations) {
        if (anno->kind == AnnotationKind::DEPRECATED) {
            std::string message = "";
            std::string since = "";
            bool strict = false;

            AST::ExtractArgumentsOfDeprecatedAnno(anno, message, since, strict);

            return strict;
        }
    }

    InternalError("Declaration was not marked as deprecated.");
    return false;
}

using std::get;

template<> void PData::Commit(Constraint& data)
{
    for (auto& [tyvar, bounds] : data) {
        bounds.lbs.commit();
        bounds.ubs.commit();
        bounds.sum.commit();
        bounds.eq.commit();
    }
}

template<> void PData::Reset(Constraint& data)
{
    for (auto& [tyvar, bounds] : data) {
        bounds.lbs.reset();
        bounds.ubs.reset();
        bounds.sum.reset();
        bounds.eq.reset();
    }
}

template<> CstVersionID PData::Stash(Constraint& data)
{
    CstVersionID ver;
    for (auto& [tyvar, bounds] : data) {
        auto id1 = bounds.lbs.stash();
        auto id2 = bounds.ubs.stash();
        auto id3 = bounds.sum.stash();
        auto id4 = bounds.eq.stash();
        ver[tyvar] = {id1, id2, id3, id4};
    }
    return ver;
}

template<> void PData::Apply(Constraint& data, CstVersionID& version)
{
    for (auto& [tyvar, ver] : version) {
        data[tyvar].lbs.apply(get<0>(ver));
        data[tyvar].ubs.apply(get<1>(ver));
        data[tyvar].sum.apply(get<2>(ver));
        data[tyvar].eq.apply(get<3>(ver));
    }
}

template<> void PData::ResetSoft(Constraint& data)
{
    for (auto& [tyvar, bounds] : data) {
        bounds.lbs.resetSoft();
        bounds.ubs.resetSoft();
        bounds.sum.resetSoft();
        bounds.eq.resetSoft();
    }
}

std::string TyVarBounds::ToString() const
{
    std::string s = "Lower bounds: ";
    s += "{";
    for (auto& ty : std::as_const(lbs)) {
        s += ty.String() + ", ";
    }
    s += "}\n";
    s += "Upper bounds: ";
    s += "{";
    for (auto& ty : std::as_const(ubs)) {
        s += ty.String() + ", ";
    }
    s += "}\n";
    s += "Sum: ";
    s += "{";
    for (auto& ty : std::as_const(sum)) {
        s += ty.String() + ", ";
    }
    s += "}\n";
    s += "Equals: ";
    s += "{";
    for (auto& ty : std::as_const(eq)) {
        s += ty.String() + ", ";
    }
    s += "}\n";
    return s;
}

std::string ToStringC(const Constraint& c)
{
    std::string s;
    for (auto& [tv, bounds] : c) {
        s += Ty::ToString(tv) + " :\n" + bounds.ToString() + "\n";
    }
    return s;
}

std::string ToStringS(const TypeSubst& m)
{
    std::string s = "[";
    for (auto& [tv, ty] : m) {
        s += Ty::ToString(tv) + " |-> " + Ty::ToString(ty) + ", ";
    }
    s += "]\n";
    return s;
}

std::string ToStringMS(const MultiTypeSubst& m)
{
    std::string s = "[";
    for (auto& [tv, tys] : m) {
        s += Ty::ToString(tv) + " |-> {";
        for (auto ty : tys) {
            s += Ty::ToString(ty) + ", ";
        }
        s += "},\n";
    }
    s += "]\n";
    return s;
}

std::string ToStringP(const SubstPack& m)
{
    return ToStringS(m.u2i) + ToStringMS(m.inst);
}
} // namespace Cangjie
