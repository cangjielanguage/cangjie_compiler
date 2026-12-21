// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "TypeCheckerImpl.h"

#include <algorithm>

#include "cangjie/AST/ASTModalInfo.h"
#include "cangjie/AST/Create.h"
#include "cangjie/AST/ModalInfo.h"
#include "cangjie/Sema/TypeManager.h"

using namespace Cangjie;
using namespace AST;

namespace {
std::vector<OwnedPtr<FuncArg>> EstimatingLengthOfString(const StrInterpolationExpr& sie)
{
    size_t size = 0;
    for (auto& expr : sie.strPartExprs) {
        if (auto ie = DynamicCast<InterpolationExpr>(expr.get())) {
            if (ie->block->GetTy()->IsPrimitive()) {
                // 10 is maximum number of digits for Int64. This is an estimate.
                size += 10;
            } else {
                // 32 is default characters length of toString return. This is an estimate.
                size += 32;
            }
        } else if (auto lce = DynamicCast<LitConstExpr>(expr.get())) {
            size += lce->stringValue.size();
        }
    }
    auto int64Ty = TypeManager::GetPrimitiveTy(TypeKind::TYPE_INT64);
    auto ctorArg = CreateLitConstExpr(LitConstKind::INTEGER, std::to_string(size), {int64Ty});
    CopyBasicInfo(&sie, ctorArg.get());
    std::vector<OwnedPtr<FuncArg>> args;
    args.emplace_back(CreateFuncArg(std::move(ctorArg)));
    return args;
}

Ptr<Decl> MatchAppendFuncByParamTy(TypeManager& t, const std::vector<Ptr<Decl>>& candidates, ModalTy paramTy)
{
    for (auto& can : candidates) {
        auto fun = StaticCast<FuncDecl>(can);
        auto funcTy = DynamicCast<FuncTy>(fun->DataTy());
        if (t.IsCopyType(paramTy.Ty())) {
            paramTy = paramTy.With({});
        }
        if (funcTy && funcTy->paramTys.size() == 1 && funcTy->paramTys[0].Ty() == paramTy.Ty() &&
            paramTy.Mode().IsSubModal(funcTy->paramTys[0].Mode())) {
            return can;
        }
    }
    return {};
}

// Keep only append/toString whose `this` mode matches the StringBuilder receiver mode.
// ~local (NOT) must match exactly: IsSubModal(NOT, x) is true for every x because NOT bits are 0.
void FilterDeclsByThisMode(std::vector<Ptr<Decl>>& candidates, ModalInfo objMode)
{
    for (auto it = candidates.begin(); it != candidates.end();) {
        auto funThisMode = TypeManager::GetThisParamMode(StaticCast<FuncDecl>(**it));
        auto modeMatch = objMode.local == Mode::NOT ? objMode == funThisMode : objMode.IsSubModal(funThisMode);
        if (!modeMatch) {
            it = candidates.erase(it);
        } else {
            ++it;
        }
    }
}

ModalInfo GetStringBuilderMode(const LitConstExpr& literal)
{
    return literal.TyMode().local == Mode::NOT ? ModalInfo{} : ModalInfo{Mode::FULL};
}
} // namespace

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::MatchToStringImpl(
    const ASTContext& ctx, const File& file, ModalTy ty)
{
    std::vector<Ptr<Decl>> found;
    if (ty->IsBuiltin()) {
        found = ExtendFieldLookup(ctx, file, ty.Ty(), "toString");
    } else {
        auto decl = Ty::GetDeclPtrOfTy(ty);
        found = FieldLookup(ctx, decl, "toString", {.file = &file});
    }
    for (auto it = found.begin(); it != found.end();) {
        auto stringDecl = importManager.GetCoreDecl<InheritableDecl>(STD_LIB_STRING);
        CJC_NULLPTR_CHECK(stringDecl);
        auto funcTy = StaticCast<FuncTy>((*it)->DataTy());
        if (!funcTy->paramTys.empty() || funcTy->retTy.Ty() != stringDecl->DataTy()) {
            // toString function have no parameter and return type is Struct-String.
            it = found.erase(it);
        } else {
            ++it;
        }
    }
    return found;
}

static void FilterToStringImpl(std::vector<Ptr<Decl>>& candidates, ModalInfo objMode)
{
    // As for explicit calls, prefer an exact receiver mode over a compatible one.
    auto exactEnd = std::partition(candidates.begin(), candidates.end(), [objMode](Ptr<Decl> decl) {
        return TypeManager::GetThisParamMode(*decl) == objMode;
    });
    if (exactEnd != candidates.begin()) {
        candidates.erase(exactEnd, candidates.end());
        return;
    }
    FilterDeclsByThisMode(candidates, objMode);
}

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::GetInterpolationToStringCandidates(
    const ASTContext& ctx, const File& file, ModalTy ty)
{
    auto found = MatchToStringImpl(ctx, file, ty);
    if (found.empty()) {
        auto toStringInterface = importManager.GetCoreDecl<InheritableDecl>(TOSTRING_NAME);
        found = FieldLookup(ctx, toStringInterface, "toString");
    }
    FilterToStringImpl(found, ty.Mode());
    return found;
}

std::vector<Ptr<Decl>> TypeChecker::TypeCheckerImpl::GetInterpolationAppendDecls(
    const ASTContext& ctx, const LitConstExpr& literal, InheritableDecl& builder)
{
    LookupInfo info{.file = literal.curFile, .lookupExtend = false};
    auto appendDecls = FieldLookup(ctx, &builder, "append", info);
    FilterDeclsByThisMode(appendDecls, GetStringBuilderMode(literal));
    return appendDecls;
}

void TypeChecker::TypeCheckerImpl::CheckDeprecatedInterpolation(const ASTContext& ctx, const LitConstExpr& literal)
{
    if (!literal.siExpr || !literal.GetTy().IsCorrect() || !literal.curFile) {
        return;
    }
    auto builder = importManager.GetCoreDecl<InheritableDecl>("StringBuilder");
    if (!builder) {
        return;
    }
    // Direct append overloads do not call toString. Check only conversions added by desugaring.
    auto appendDecls = GetInterpolationAppendDecls(ctx, literal, *builder);
    for (const auto& part : literal.siExpr->strPartExprs) {
        auto ie = DynamicCast<InterpolationExpr>(part.get());
        if (!ie || !ie->block || !ie->block->GetTy().IsCorrect() || !ie->curFile) {
            continue;
        }
        auto ty = ie->block->GetTy();
        if (MatchAppendFuncByParamTy(typeManager, appendDecls, ty)) {
            continue;
        }
        auto candidates = GetInterpolationToStringCandidates(ctx, *ie->curFile, ty);
        if (candidates.size() == 1 && candidates.front()->HasAnno(AnnotationKind::DEPRECATED)) {
            DiagnoseDeprecatedUsage(ie, candidates.front());
        }
    }
}

OwnedPtr<CallExpr> TypeChecker::TypeCheckerImpl::DesugarStrPartExpr(
    const ASTContext& ctx, Expr& expr, const std::vector<Ptr<Decl>> appendDecls, VarDecl& sbItem)
{
    // Create append's argument, must be a primitive type or a subclass of ToString.
    std::vector<OwnedPtr<FuncArg>> appendArgs;
    Ptr<Decl> appendDecl = nullptr;
    CJC_NULLPTR_CHECK(expr.curFile);
    if (auto ie = DynamicCast<InterpolationExpr>(&expr)) {
        // For interpolation part.
        CJC_ASSERT(ie->block && ie->block->GetTy().IsCorrect());
        // Find an 'append' function that matches ie->block->GetTy().
        auto matchedAppend = MatchAppendFuncByParamTy(typeManager, appendDecls, ie->block->GetTy());
        if (matchedAppend) {
            // CreateFuncArg wraps the block in a '$dummy' RefExpr and copies the block's position
            // onto it, so no manual position fix-up is needed here.
            appendArgs.emplace_back(CreateFuncArg(std::move(ie->block)));
            // Select append of the corresponding parameter type version: $tmp.append({...}).
            appendDecl = matchedAppend;
        } else {
            auto candidates = GetInterpolationToStringCandidates(ctx, *expr.curFile, ie->block->GetTy());
            if (candidates.size() != 1) {
                auto kind = candidates.empty() ? DiagKind::sema_no_match_function_declaration_for_call
                                               : DiagKind::sema_ambiguous_match;
                diag.Diagnose(*ie, kind, "toString");
                return nullptr;
            }
            auto target = candidates.front();
            auto toStringFunc = CreateMemberAccess(std::move(ie->block), *target);
            CopyBasicInfo(toStringFunc->baseExpr.get(), toStringFunc.get());
            auto toStringCall = CreateCallExpr(std::move(toStringFunc), {});
            auto funcTy = StaticCast<FuncTy*>(target->DataTy());
            toStringCall->SetTy(funcTy->retTy);
            toStringCall->resolvedFunction = DynamicCast<FuncDecl*>(target);
            appendArgs.emplace_back(CreateFuncArg(std::move(toStringCall)));
            // Select append of with Struct-String type version, and add toString call: $tmp.append({...}.toString()).
            appendDecl = MatchAppendFuncByParamTy(typeManager, appendDecls, funcTy->retTy);
        }
    } else if (auto lce = DynamicCast<LitConstExpr>(&expr)) {
        // There is always an extra empty string at the end of the interpolation string, and there is no need to
        // generate an empty string.
        if (lce->rawString.empty()) {
            return nullptr;
        }
        // For String Literal.
        appendDecl = MatchAppendFuncByParamTy(typeManager, appendDecls, expr.GetTy());
        appendArgs.emplace_back(CreateFuncArg(ASTCloner::Clone(Ptr(&expr))));
    }
    CJC_ASSERT(appendDecl);
    auto appendFunc = CreateMemberAccess(CreateRefExpr(sbItem), *appendDecl);
    CopyBasicInfo(&expr, appendFunc->baseExpr.get());
    CopyBasicInfo(&expr, appendFunc.get());
    // sb.append() return type is unit.
    auto appendCall = CreateCallExpr(
        std::move(appendFunc), std::move(appendArgs), nullptr, {TypeManager::GetPrimitiveTy(TypeKind::TYPE_UNIT)});
    appendCall->resolvedFunction = StaticCast<FuncDecl>(appendDecl);
    return appendCall;
}

/**
 * Desugar InterpolationExpr to Stringbuilder
 * *************** before desugar ****************
 * var count: Int64 = 10
 * var obj: ToStringInstance = ToStringInstance()
 * let interps = "There are ${count * count} ${obj}."
 * *************** after desugar ****************
 * let interps = {
 *     var $tmpN = StringBuilder()           // or StringBuilder(...) @local! when target is local
 *     $tmpN.append("There are ")
 *     $tmpN.append(count * count)
 *     $tmpN.append(" ")
 *     $tmpN.append(obj.toString())
 *     $tmpN.append(".")
 *     $tmpN.toString()
 * }
 * */
void TypeChecker::TypeCheckerImpl::DesugarStrInterpolationExpr(ASTContext& ctx, LitConstExpr& litConstExpr)
{
    CJC_NULLPTR_CHECK(litConstExpr.curFile);
    auto siexpr = litConstExpr.siExpr.get();
    auto blk = MakeOwned<Block>();
    CopyBasicInfo(siexpr, blk.get());
    blk->EnableAttr(Attribute::COMPILER_ADD);
    // Use litConstExpr ty (may carry @local!/@local? from check) rather than siexpr's ~local String.
    auto resultTy = litConstExpr.GetTy();
    blk->SetTy(resultTy);
    auto sbMode = GetStringBuilderMode(litConstExpr);
    // Create StringBuilder constructor call.
    auto sbDecl = importManager.GetCoreDecl<InheritableDecl>("StringBuilder");
    CJC_NULLPTR_CHECK(sbDecl);
    // Roughly estimate the length of the interpolated string, which is used to initialize the StringBuilder capacity.
    auto sbCtor = CreateRefExpr(*sbDecl);
    CopyBasicInfo(siexpr, sbCtor.get());
    auto sbCtorCall = CreateCallExpr(std::move(sbCtor), EstimatingLengthOfString(*siexpr));
    sbCtorCall->baseFunc->EnableAttr(Attribute::IMPLICIT_ADD);
    if (sbMode.local == Mode::FULL) {
        // Select exclave init(this @local!, capacity) via call-site modal.
        sbCtorCall->modal.SetAt(siexpr->begin);
        sbCtorCall->modal.SetLocal(ASTMode::FULL, siexpr->begin);
    }
    auto tmpVar = CreateTmpVarDecl(nullptr, sbCtorCall.get());
    CopyBasicInfo(siexpr, tmpVar.get());
    blk->body.emplace_back(std::move(tmpVar));
    // Get '$tmpN' var declaration, and synthesize it's ty by initializer expression.
    auto sbItem = StaticCast<VarDecl*>(blk->body.front().get());
    CopyNodeScopeInfo(siexpr, sbItem);
    // Local variable names do not require mangling.
    sbItem->EnableAttr(Attribute::NO_MANGLE);
    sbItem->SetTy(SynthesizeWithoutRecover({ctx, SynPos::EXPR_ARG}, sbItem->initializer.get()));
    // Get all StringBuilder append candidate functions matching the builder's this mode.
    auto appendDecls = GetInterpolationAppendDecls(ctx, litConstExpr, *sbDecl);
    // Generate append call for every string part expr.
    for (auto& expr : siexpr->strPartExprs) {
        // Create '$tmpN.append' call and insert into block.
        auto appendCall = DesugarStrPartExpr(ctx, *expr, appendDecls, *sbItem);
        if (appendCall == nullptr) {
            continue;
        }
        blk->body.emplace_back(std::move(appendCall));
    }
    auto field = MatchToStringImpl(ctx, *litConstExpr.curFile, sbDecl->GetTy());
    FilterToStringImpl(field, sbMode);
    CJC_ASSERT(field.size() == 1);
    auto toStringFunc = CreateMemberAccess(CreateRefExpr(*sbItem), *field[0]);
    CopyBasicInfo(sbCtorCall.get(), toStringFunc->baseExpr.get());
    CopyBasicInfo(sbCtorCall.get(), toStringFunc.get());
    auto toStringCall = CreateCallExpr(std::move(toStringFunc), {});
    auto funcTy = StaticCast<FuncTy*>(field[0]->DataTy());
    toStringCall->SetTy(funcTy->retTy);
    toStringCall->resolvedFunction = DynamicCast<FuncDecl*>(field[0]);
    CopyBasicInfo(sbCtorCall.get(), toStringCall.get());
    blk->body.emplace_back(std::move(toStringCall));
    AddCurFile(*blk, litConstExpr.curFile);
    litConstExpr.desugarExpr = std::move(blk);
}
