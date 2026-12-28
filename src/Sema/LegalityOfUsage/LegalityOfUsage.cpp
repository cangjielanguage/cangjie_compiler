// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements legality of usage checking after sema type completed.
 */

#include "TypeCheckerImpl.h"

#include <queue>

#include "Diags.h"
#include "InitializationChecker.h"
#include "cangjie/AST/Node.h"
#include "cangjie/Utils/CastingTemplate.h"
#include "cangjie/Utils/ProfileRecorder.h"

namespace Cangjie {
using namespace AST;

namespace {
const ArrayLit* GetFinalVariadicPack(const Node& node)
{
    auto call = DynamicCast<const CallExpr*>(&node);
    if (!call || call->callKind != CallKind::CALL_VARIADIC_FUNCTION || !call->GetTy().IsCorrect()) {
        return nullptr;
    }
    auto expanded = DynamicCast<const CallExpr*>(call->desugarExpr.get());
    if (!expanded || expanded->sourceExpr != call) {
        return nullptr;
    }
    // A subsequent desugaring may have moved arguments out of this call.
    const FuncArg* pack = nullptr;
    for (const auto& arg : expanded->args) {
        if (!arg || !arg->name.Empty()) {
            break;
        }
        pack = arg.get();
    }
    return pack ? DynamicCast<const ArrayLit*>(pack->expr.get()) : nullptr;
}

const Generic* GetLexicalGeneric(const Node& node)
{
    if (auto body = DynamicCast<const FuncBody*>(&node)) {
        return body->generic.get();
    }
    auto decl = DynamicCast<const Decl*>(&node);
    return decl ? decl->generic.get() : nullptr;
}

bool HasUnboundEnumArgument(const Node& node, const std::vector<const Generic*>& scopes)
{
    auto expr = DynamicCast<const NameReferenceExpr*>(&node);
    if (!expr || !expr->GetTy().IsCorrect() || !expr->GetTy()->IsEnum()) {
        return false;
    }
    auto target = expr->GetTarget();
    if (!target || !target->TestAttr(Attribute::ENUM_CONSTRUCTOR) || !target->GetGeneric()) {
        return false;
    }
    for (auto ty : expr->GetTy()->GetGenericTyArgs()) {
        auto generic = DynamicCast<GenericsTy*>(ty.Ty());
        if (!generic || !generic->decl) {
            continue;
        }
        auto binds = [generic](const Generic* scope) {
            return std::any_of(scope->typeParameters.begin(), scope->typeParameters.end(),
                [generic](const auto& param) { return param.get() == generic->decl; });
        };
        if (std::none_of(scopes.begin(), scopes.end(), binds)) {
            return true;
        }
    }
    return false;
}

void CheckFinalVariadicEnumArguments(Package& pkg, DiagnosticEngine& diag)
{
    std::vector<const Generic*> scopes;
    std::unordered_set<const Node*> packs;
    size_t packDepth = 0;
    Walker(&pkg, [&](Ptr<Node> node) {
        if (auto scope = GetLexicalGeneric(*node)) {
            scopes.emplace_back(scope);
        }
        if (auto pack = GetFinalVariadicPack(*node)) {
            packs.insert(pack);
        }
        packDepth += packs.count(node.get());
        if (packDepth != 0 && HasUnboundEnumArgument(*node, scopes)) {
            diag.Diagnose(*node, DiagKind::sema_generic_type_without_type_argument);
            return VisitAction::SKIP_CHILDREN;
        }
        return VisitAction::WALK_CHILDREN;
    }, [&](Ptr<Node> node) {
        packDepth -= packs.erase(node.get());
        if (GetLexicalGeneric(*node)) {
            scopes.pop_back();
        }
        return VisitAction::KEEP_DECISION;
    }).Walk();
}

bool IsImplicitDefaultArgument(const Node& node)
{
    return node.astKind == ASTKind::FUNC_ARG && node.TestAttr(Attribute::HAS_INITIAL);
}

void WalkCaptureNodes(Ptr<Node> root, const std::function<VisitAction(Ptr<Node>)>& visitor)
{
    if (!root) {
        return;
    }
    Walker(root, [&visitor](Ptr<Node> node) {
        // Call-site default arguments are clones of parameter defaults already analyzed at the declaration.
        if (IsImplicitDefaultArgument(*node)) {
            return VisitAction::SKIP_CHILDREN;
        }
        return visitor(node);
    }).Walk();
}

void WalkCaptureExpressions(FuncBody& fb, const std::function<VisitAction(Ptr<Node>)>& visitor)
{
    WalkCaptureNodes(fb.body.get(), visitor);
    for (auto& paramList : fb.paramLists) {
        if (!paramList) {
            continue;
        }
        for (auto& param : paramList->params) {
            if (param && param->assignment) {
                WalkCaptureNodes(param->assignment.get(), visitor);
            }
        }
    }
}

Ptr<FuncBody> GetCaptureCallee(const CallExpr& call)
{
    if (!call.baseFunc) {
        return nullptr;
    }
    if (auto ref = DynamicCast<RefExpr*>(call.baseFunc.get())) {
        if (auto target = DynamicCast<FuncDecl*>(ref->ref.target)) {
            return target->funcBody.get();
        }
    }
    if (auto lambda = DynamicCast<LambdaExpr*>(call.baseFunc.get())) {
        return lambda->funcBody.get();
    }
    return nullptr;
}

struct CaptureDependencies {
    std::unordered_set<Ptr<Decl>> locals;
    std::unordered_set<Ptr<FuncBody>> callees;
};

CaptureDependencies CollectCaptureDependencies(FuncBody& body)
{
    CaptureDependencies dependencies;
    // The function body and its default arguments share the same capture boundary.
    WalkCaptureExpressions(body, [&](Ptr<Node> node) {
        if (auto var = DynamicCast<VarDecl*>(node); var && var->isVar) {
            dependencies.locals.insert(var);
        }
        if (auto call = DynamicCast<CallExpr*>(node)) {
            if (auto callee = GetCaptureCallee(*call); callee && callee != &body) {
                dependencies.callees.insert(callee);
            }
        }
        return VisitAction::WALK_CHILDREN;
    });
    return dependencies;
}

void PropagateCaptures(Node& root)
{
    std::unordered_map<Ptr<FuncBody>, CaptureDependencies> dependencies;
    std::unordered_map<Ptr<FuncBody>, std::vector<Ptr<FuncBody>>> callers;
    std::queue<Ptr<FuncBody>> pending;
    std::unordered_set<Ptr<FuncBody>> queued;
    WalkCaptureNodes(&root, [&](Ptr<Node> node) {
        auto body = DynamicCast<FuncBody*>(node);
        if (!body || !body->body) {
            return VisitAction::WALK_CHILDREN;
        }
        auto info = CollectCaptureDependencies(*body);
        for (auto callee : info.callees) {
            callers[callee].push_back(body);
            if (!callee->capturedVars.empty() && queued.insert(callee).second) {
                pending.push(callee);
            }
        }
        dependencies.emplace(body, std::move(info));
        return VisitAction::WALK_CHILDREN;
    });
    // Callers can filter different local variables, so propagate every external capture.
    while (!pending.empty()) {
        auto callee = pending.front();
        pending.pop();
        queued.erase(callee);
        for (auto caller : callers.at(callee)) {
            auto& locals = dependencies.at(caller).locals;
            auto previousSize = caller->capturedVars.size();
            std::copy_if(callee->capturedVars.begin(), callee->capturedVars.end(),
                std::inserter(caller->capturedVars, caller->capturedVars.begin()),
                [&locals](auto ref) { return locals.count(ref->GetTarget()) == 0; });
            if (caller->capturedVars.size() == previousSize) {
                continue;
            }
            caller->captureKind = CaptureKind::TRANSITIVE_CAPTURE;
            if (callers.count(caller) != 0 && queued.insert(caller).second) {
                pending.push(caller);
            }
        }
    }
}
} // namespace

void TypeChecker::TypeCheckerImpl::CheckLegalityOfUsage(ASTContext& ctx, AST::Package& pkg)
{
    Utils::ProfileRecorder recorder("Post TypeCheck", "CheckLegalityOfUsage");
    CheckFinalVariadicEnumArguments(pkg, diag);
    // Check whether value type decl contains value type recursive dependency.
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckValueTypeRecursive");
        CheckValueTypeRecursive(pkg);
    }
    // Check legality of reference usage.
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckLegalityOfReference");
        CheckLegalityOfReference(ctx, pkg);
        CheckCFuncLambdaExternalGenerics(ctx, pkg);
    }
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckStaticMembersWithGeneric");
        CheckStaticMembersWithGeneric(pkg);
    }
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckUsageOfDeprecated");
        CheckUsageOfDeprecated(ctx, pkg);
    }
    // Check initialization.
    if (!ci->invocation.globalOptions.disableSemaVic) {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "InitializationChecker");
        InitializationChecker::Check(*ci, ctx);
    }
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckGlobalVarInitialization");
        CheckGlobalVarInitialization(ctx, pkg);
    }
    // CFunc must be called in an unsafe block.
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckLegalityOfUnsafeAndInout");
        CheckLegalityOfUnsafeAndInout(ctx, pkg);
    }
    // Check structure declaration inheritance.
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckInheritance");
        CheckInheritance(pkg);
    }
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckClosures");
        CheckClosures(ctx, pkg);
    }
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckAccessLevelValidity");
        CheckAccessLevelValidity(pkg);
    }
    {
        Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckAllInvocationHasImpl");
        CheckAllInvocationHasImpl(ctx, pkg);
    }
    Utils::ProfileRecorder phase("CheckLegalityOfUsage", "CheckSubscriptLegality");
    CheckSubscriptLegality(pkg);
}

void TypeChecker::TypeCheckerImpl::CheckStaticMemberWithGeneric(
    Decl& member, const std::vector<ModalTy>& outerGenericTys)
{
    // Static member variables, properties and init func can't depend on generic parameters of outer type.
    if (!member.TestAttr(Attribute::STATIC) || outerGenericTys.empty()) {
        return;
    }
    if (member.astKind != ASTKind::VAR_DECL && member.astKind != ASTKind::PROP_DECL && !IsStaticInitializer(member)) {
        return;
    }
    auto preVisitor = [this, outerGenericTys](Ptr<Node> node) {
        if (node == nullptr || (!Is<RefExpr>(node) && !Is<RefType>(node))) {
            return VisitAction::WALK_CHILDREN;
        }
        // Because static member var and prop cannot themselves declare generic parameters, static member var and
        // prop cannot contain any outside generic types.
        if (node->GetTy() && node->GetTy()->HasGeneric() && !node->begin.IsZero()) {
            std::set<DataTy> targetTys;
            for (auto& usedTy : node->GetTy()->GetGenericTyArgs()) {
                if (usedTy && Utils::In(usedTy, outerGenericTys)) {
                    targetTys.emplace(usedTy.Ty());
                    break;
                }
            }
            Sema::DiagForStaticVariableDependsGeneric(diag, *node, targetTys);
            return VisitAction::SKIP_CHILDREN;
        }
        // If the static var/let's initialization expression contains a static member function call of a generic class,
        // it's also not legal.
        // eg: class A<T> { static func foo() {1}; static var a = foo(); }
        //     'static var a = foo()' will be same as 'static var a = A<T>.foo()'.
        auto ref = node->astKind == ASTKind::REF_EXPR ? StaticCast<RefExpr>(node)->ref : StaticCast<RefType>(node)->ref;
        auto needDiag = ref.target &&
            (ref.target->astKind == ASTKind::FUNC_DECL || ref.target->astKind == ASTKind::PROP_DECL) &&
            ref.target->TestAttr(Attribute::STATIC) && ref.target->outerDecl && ref.target->outerDecl->GetTy() &&
            ref.target->outerDecl->GetTy()->HasGeneric();
        if (needDiag) {
            std::set<DataTy> rs;
            for (auto ty : ref.target->outerDecl->GetTy()->GetGenericTyArgs()) {
                rs.insert(ty.Ty());
            }
            Sema::DiagForStaticVariableDependsGeneric(diag, *node, rs);
            return VisitAction::SKIP_CHILDREN;
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker(&member, preVisitor).Walk();
}

void TypeChecker::TypeCheckerImpl::CheckStaticMembersWithGeneric(const Package& pkg)
{
    IterateToplevelDecls(pkg, [this](auto& decl) {
        if (!decl || !decl->generic || decl->generic->typeParameters.empty()) {
            return;
        }
        for (auto& member : decl->GetMemberDecls()) {
            std::vector<ModalTy> outersideGenericParamTys;
            for (auto& tp : decl->generic->typeParameters) {
                CJC_ASSERT(tp && tp->GetTy().IsCorrect());
                outersideGenericParamTys.emplace_back(tp->GetTy());
            }
            CheckStaticMemberWithGeneric(*member, outersideGenericParamTys);
        }
    });
}

namespace {
class StructRecursionChecker {
public:
    explicit StructRecursionChecker(DiagnosticEngine& diag) : diag(diag) {}

    void Check(StructDecl& decl)
    {
        auto [entry, inserted] = storedParams.try_emplace(&decl);
        if (!inserted) {
            if (!entry->second) {
                DiagnoseCycle(decl);
            }
            return;
        }

        // Cache the parameters stored by value, so each use only follows the corresponding arguments.
        auto& result = entry->second;
        path.push_back(&decl);
        std::unordered_set<DataTy> params;
        for (auto& member : decl.GetMemberDecls()) {
            if (member->astKind == ASTKind::VAR_DECL && !member->TestAttr(Attribute::STATIC)) {
                VisitType(member->DataTy(), params);
            }
        }
        path.pop_back();
        result.emplace();
        if (decl.generic) {
            const auto& formals = decl.generic->typeParameters;
            for (size_t i = 0; i < formals.size(); ++i) {
                if (params.count(formals[i]->DataTy())) {
                    result->push_back(i);
                }
            }
        }
    }

private:
    void VisitType(DataTy ty, std::unordered_set<DataTy>& params)
    {
        if (!ty) {
            return;
        }
        if (ty->IsGeneric()) {
            params.insert(ty);
        } else if (ty->IsTuple() || Is<VArrayTy>(ty)) {
            for (auto element : ty->TyArgs()) {
                VisitType(element, params);
            }
        } else if (auto st = DynamicCast<StructTy>(ty); st && st->declPtr && !st->IsStructArray()) {
            auto decl = st->declPtr;
            Check(*decl);
            const auto& indices = storedParams.at(decl);
            if (!indices || indices->empty()) {
                return;
            }
            // The declaration is complete before following arguments: Box<Box<Int64>> is finite.
            path.push_back(decl);
            auto args = st->TyArgs();
            for (auto index : *indices) {
                if (index < args.size()) {
                    VisitType(args[index], params);
                }
            }
            path.pop_back();
        }
    }

    void DiagnoseCycle(StructDecl& decl)
    {
        std::string cycle;
        for (auto it = std::find(path.begin(), path.end(), &decl); it != path.end(); ++it) {
            cycle += (*it)->identifier + "->";
        }
        cycle += decl.identifier;
        diag.Diagnose(decl, DiagKind::sema_value_type_recursive, cycle.c_str());
    }

    DiagnosticEngine& diag;
    std::vector<Ptr<StructDecl>> path;
    // An empty optional denotes a declaration currently being checked.
    std::unordered_map<Ptr<StructDecl>, std::optional<std::vector<size_t>>> storedParams;
};
} // namespace

void TypeChecker::TypeCheckerImpl::CheckValueTypeRecursive(const Package& pkg)
{
    StructRecursionChecker checker{diag};
    IterateToplevelDecls(pkg, [&checker](auto& decl) {
        if (auto sd = DynamicCast<StructDecl>(decl.get())) {
            checker.Check(*sd);
        }
    });
}

void TypeChecker::TypeCheckerImpl::CheckClosures(const ASTContext& ctx, Node& node) const
{
    // 1. mark all reference capture status.
    WalkCaptureNodes(&node, [&ctx, this](Ptr<Node> node) {
        if (auto ma = DynamicCast<MemberAccess*>(node); ma && ma->baseExpr && IsThisOrSuper(*ma->baseExpr)) {
            MarkAndCheckRefExprVarCaptureStatus(ctx, *ma);
        } else if (auto re = DynamicCast<RefExpr*>(node); re) {
            MarkAndCheckRefExprVarCaptureStatus(ctx, *re);
        }
        return VisitAction::WALK_CHILDREN;
    });
    // 2. Propagate mutable captures through calls before diagnosing closure use.
    PropagateCaptures(node);

    // 3. diagnose for invalid capture.

    // We produce different error messages for lambdas written by the user and lambdas introduced by the parser for
    // spawn- and try-handle-expressions.
    // To distinguish these, we maintain `lambdaSourceStack` so as to remember what kind of expression the parent of the
    // lambda expression is.
    auto asLambdaSource = [](Ptr<Node> n) {
        switch (n->astKind) {
            case ASTKind::SPAWN_EXPR:
                return LambdaSource::SPAWN;
                break;
            case ASTKind::TRY_EXPR:
                // NB: The special try-handle error message only applies to try-, handle-, and finally-blocks in
                // try-expressions with at least one handle-block.
                // Luckily, however, when there is no handle-block, the parent of any potential lambda is a block node
                // instead of a TryExpr.
                return LambdaSource::TRY_HANDLE;
                break;
            default:
                return LambdaSource::USER;
                break;
        }
    };
    std::vector<LambdaSource> lambdaSourceStack;
    lambdaSourceStack.push_back(asLambdaSource(&node));

    auto preAction = [&ctx, &lambdaSourceStack, &asLambdaSource, this](Ptr<Node> n) {
        CheckLegalUseOfClosure(ctx, *n, lambdaSourceStack.back());
        lambdaSourceStack.push_back(asLambdaSource(n));
        return VisitAction::WALK_CHILDREN;
    };
    auto postAction = [&lambdaSourceStack](Ptr<Node>) {
        lambdaSourceStack.pop_back();
        return VisitAction::WALK_CHILDREN;
    };

    Walker(&node, preAction, postAction).Walk();
}

void TypeChecker::TypeCheckerImpl::CheckSubscriptLegality(Node& node)
{
    auto postVisit = [this](Ptr<Node> node) -> VisitAction {
        if (node->astKind != ASTKind::SUBSCRIPT_EXPR) {
            return VisitAction::WALK_CHILDREN;
        }
        auto se = StaticCast<SubscriptExpr*>(node);
        // Checking the Validity of VArray Subscript Access
        if (!se->baseExpr || !se->baseExpr->GetTy().IsCorrect() || !Is<VArrayTy>(se->baseExpr->DataTy())) {
            return VisitAction::WALK_CHILDREN;
        }
        auto varrTy = StaticCast<VArrayTy*>(se->baseExpr->DataTy());
        CJC_ASSERT(!se->indexExprs.empty());
        if (se->indexExprs[0]->isConst) {
            auto index = se->indexExprs[0]->constNumValue.asInt;
            if (index.IsOutOfRange()) {
                return VisitAction::SKIP_CHILDREN;
            }
            if (index.Uint64() >= static_cast<uint64_t>(varrTy->size) && se->ShouldDiagnose(true)) {
                auto builder = diag.Diagnose(*se, DiagKind::sema_builtin_index_in_bound, VARRAY_NAME);
                std::string hint;
                if (index.Int64() < 0) {
                    hint = "'VArray' index can not be negative";
                } else {
                    hint = "'VArray' index " + index.GetValue() + " is past the end of 'VArray' (which contains " +
                        std::to_string(varrTy->size) + " elements)";
                }
                builder.AddHint(*se->indexExprs[0], hint);
                return VisitAction::SKIP_CHILDREN;
            }
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker walker(&node, nullptr, postVisit);
    walker.Walk();
}

void TypeChecker::TypeCheckerImpl::CheckAllInvocationHasImpl(const ASTContext& ctx, Node& node)
{
    auto preVisit = [this, &ctx](Ptr<Node> node) -> VisitAction {
        if (node->astKind != ASTKind::MEMBER_ACCESS) {
            return VisitAction::WALK_CHILDREN;
        }
        auto& ma = *RawStaticCast<MemberAccess*>(node);
        auto target = ma.GetTarget();
        if (!target) {
            return VisitAction::WALK_CHILDREN;
        }
        bool isInterfaceAccess = ma.baseExpr && ma.baseExpr->GetTy() && ma.baseExpr->GetTy()->IsInterface();
        bool isStaticFuncOrProp = target->TestAttr(Attribute::STATIC) && target->IsFuncOrProp() && target->outerDecl;
        if (isInterfaceAccess && isStaticFuncOrProp) {
            std::unordered_set<Ptr<AST::Decl>> traversedDecls = {};
            MultiTypeSubst typeMapping;
            if (ma.matchedParentTy && target->outerDecl->GetTy()) {
                typeMapping = promotion.GetPromoteTypeMapping(ma.matchedParentTy.Ty(), target->outerDecl->DataTy());
            }
            auto baseDecl = Ty::GetDeclPtrOfTy(ma.baseExpr->GetTy());
            MultiTypeSubst typeMapping1;
            if (baseDecl->GetTy()) {
                typeMapping1 = promotion.GetPromoteTypeMapping(ma.baseExpr->DataTy(), baseDecl->DataTy());
            }
            typeMapping.merge(typeMapping1);
            auto ret = CheckInvokeTargetHasImpl(ctx, ma.baseExpr->GetTy(), *target, typeMapping, traversedDecls);
            if (ret.first && ret.second) {
                auto retTarget = ret.second->GetTarget();
                std::string strType = retTarget->IsFunc() ? "function" : "property";
                std::string strNote = "indirect use of unimplemented " + strType + " reference here";
                auto builder = diag.DiagnoseRefactor(
                    DiagKindRefactor::sema_interface_call_with_unimplemented_call, ma, strType, retTarget->identifier);
                builder.AddNote(MakeRange(ret.second->begin, ret.second->end), strNote);
                return VisitAction::SKIP_CHILDREN;
            }
        }
        return VisitAction::WALK_CHILDREN;
    };
    Walker walker(&node, preVisit);
    walker.Walk();
}
} // namespace Cangjie
