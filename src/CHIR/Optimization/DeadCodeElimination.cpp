// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Optimization/DeadCodeElimination.h"

#include "cangjie/CHIR/Analysis/Utils.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"

#include <future>
#include <queue>
#include <unordered_map>
#include <vector>

namespace Cangjie::CHIR {

DeadCodeElimination::DeadCodeElimination(CHIRBuilder& builder, DiagnosticEngine& diag, const Package& curPkg)
    : builder(builder), diag(diag), curPkg(curPkg)
{
}

namespace {
const std::string STD_CORE_FUTURE_MANGLED_NAME = "_CNat6Future";

void DumpForDebug(const Ptr<Expression> expr, const Ptr<Function> func, bool isDebug)
{
    if (!isDebug) {
        return;
    }
    std::string message;
    if (expr != nullptr) {
        message = "[DCE] The " + expr->GetExprKindName() + " expression" + ToPosInfo(expr->GetDebugLocation()) +
            " has been deleted\n";
    }
    if (func != nullptr) {
        message = "[DCE] The " + func->GetIdentifier() + " function of " + func->GetPackageName() + " package" +
            ToPosInfo(func->GetDebugLocation()) + " has been deleted\n";
    }
    std::cout << message;
}

std::string GetFuncIdent(const Function& func)
{
    if (func.GetFuncKind() == FuncKind::GETTER) {
        return "get";
    } else if (func.GetFuncKind() == FuncKind::SETTER) {
        return "set";
    }
    return func.GetSrcCodeIdentifier();
}

void ClearRemovedFuncParamDftValHostParam(Package& package)
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        if (func->TestAttr(Attribute::IMPORTED)) {
            continue;
        }
        auto hostFunc = func->GetParamDftValHostFunc();
        if (hostFunc != nullptr && hostFunc->IsFuncWithBody() && hostFunc->GetBody() == nullptr) {
            func->ClearParamDftValHostParam();
        }
    }
}

bool ReflectPackageIsUsed(const Package& package) {
    for (auto def : package.GetAllImportedCustomTypeDef()) {
        if (def->GetPackageName() == Cangjie::REFLECT_PACKAGE_NAME) {
            return true;
        }
    }
    for (auto func: package.GetGlobalFuncsWithBody()) {
        if (func->IsImportedFunc() && func->GetPackageName() == Cangjie::REFLECT_PACKAGE_NAME) {
            return true;
        }
    }
    for (auto var : package.GetGlobalVarsWithInit()) {
        if (var->IsImportedVar() && var->GetPackageName() == Cangjie::REFLECT_PACKAGE_NAME) {
            return true;
        }
    }
    return false;
}
bool HasAnnotationsToCheck(const Function& func)
{
    if (!func.GetAnnoInfo().GetCustomAnnoInstances().empty()) {
        return true;
    }
    for (auto param : func.GetParams()) {
        if (!param->GetAnnoInfo().GetCustomAnnoInstances().empty()) {
            return true;
        }
    }
    return false;
}
}  // namespace

void DeadCodeElimination::UselessFuncElimination(Package& package, const GlobalOptions& opts)
{
    auto allFuncs = package.GetGlobalFunctions();
    auto usingReflectPackage = ReflectPackageIsUsed(curPkg);
    std::vector<Function*> funcsToBeRemoved;
    do {
        funcsToBeRemoved.clear();
        auto it = allFuncs.begin();
        while (it != allFuncs.end()) {
            // Preserve declarations for target checking without changing unused-function diagnostics.
            if ((*it)->TestAttr(Attribute::IMPORTED) || HasAnnotationsToCheck(**it)) {
                ++it;
                continue;
            }
            if (CheckUselessFunc(**it, opts, usingReflectPackage)) {
                funcsToBeRemoved.emplace_back(*it);
                DumpForDebug(nullptr, *it, opts.chirDebugOptimizer);
                it = allFuncs.erase(it);
            } else {
                ++it;
            }
        }
        for (auto func : funcsToBeRemoved) {
            func->DestroySelf();
        }
    } while (!funcsToBeRemoved.empty());
    package.SetAllGlobalFuncs(std::move(allFuncs));
    ClearRemovedFuncParamDftValHostParam(package);
}

void DeadCodeElimination::ReportUnusedCode(const Package& package, const GlobalOptions& opts)
{
    for (auto globalVar : package.GetGlobalVarsWithInit()) {
        ReportUnusedGlobalVar(*globalVar);
    }

    // `ReflectPackageIsUsed` scans all imported decls of the package, so it must be computed once
    // here rather than per-function inside `ReportUnusedFunc` (see issue #987).
    auto usingReflectPackage = ReflectPackageIsUsed(curPkg);
    for (auto func : package.GetGlobalFuncsWithBody()) {
        ReportUnusedFunc(*func, opts, usingReflectPackage);
        bool isCommonFunctionWithoutBody = func->TestAttr(Attribute::SKIP_ANALYSIS);
        if (isCommonFunctionWithoutBody) {
            continue; // Nothing to visit
        }
        ReportUnusedCodeInFunc(*func->GetBody(), opts);
    }
}

void DeadCodeElimination::TryReportUnusedOnExpr(Expression& expr, const GlobalOptions& opts, bool blockUsed)
{
    ReportUnusedLocalVariable(expr, opts.enableCompileDebug);
    if (blockUsed) {
        ReportUnusedExpression(expr);
    }
    if (expr.GetExprKind() == ExprKind::LAMBDA) {
        ReportUnusedCodeInFunc(*StaticCast<const Lambda>(expr).GetBody(), opts);
    }
}

void DeadCodeElimination::ReportUnusedCodeInFunc(const BlockGroup& body, const GlobalOptions& opts)
{
    for (auto block : body.GetBlocks()) {
        auto blockUsed = !CheckUselessBlock(*block);
        for (auto expr : block->GetExpressions()) {
            TryReportUnusedOnExpr(*expr, opts, blockUsed);
        }
    }
}

void DeadCodeElimination::ReportUnusedFunc(const Function& func, const GlobalOptions& opts, bool usingReflectPackage)
{
    if (func.Get<SkipCheck>() == SkipKind::SKIP_DCE_WARNING) {
        return;
    }

    // generic func check will implement in future
    if (func.TestAttr(Attribute::GENERIC_INSTANTIATED) || func.TestAttr(Attribute::GENERIC)) {
        return;
    }

    if (func.GetParentCustomTypeDef() != nullptr) {
        if (func.GetParentCustomTypeDef()->TestAttr(Attribute::GENERIC_INSTANTIATED) ||
            func.GetParentCustomTypeDef()->TestAttr(Attribute::GENERIC)) {
            return;
        }
    }

    // report unreachable function when functiong has nothing parameter
    // case like: func foo(a : Nothing){0}
    for (auto param : func.GetParams()) {
        if (param->GetType()->IsNothing()) {
            auto expr = param->GetDebugExpr();
            if (!expr) {
                continue;
            }
            auto [res, nodeRange] = GetDebugPos(*expr);
            if (res && !IsCrossPackage(nodeRange.begin, curPkg.GetName(), diag)) {
                diag.DiagnoseRefactor(DiagKindRefactor::chir_dce_unreachable_function, nodeRange);
            }
            continue;
        }
    }
    if (auto funcKind = func.GetFuncKind();
        funcKind == FuncKind::DEFAULT_PARAMETER_FUNC || funcKind == FuncKind::FINALIZER) {
        return;
    }
    // check unused function
    if (!func.TestAttr(Attribute::COMPILER_ADD) && CheckUselessFunc(func, opts, usingReflectPackage)) {
        auto ident = GetFuncIdent(func);
        auto debugPos = GetDebugPos(func);
        if (ident == "main") {
            DiagUnusedCode(debugPos, DiagKindRefactor::chir_dce_unused_function_main);
        } else {
            DiagUnusedCode(debugPos, DiagKindRefactor::chir_dce_unused_function, ident);
        }
    }
}

static bool IsExternalDecl(const Value& v)
{
    if (v.Get<LinkTypeInfo>() == Cangjie::Linkage::EXTERNAL) {
        return true;
    }
    // const var/func never have external linkage
    if (!v.TestAttr(Attribute::PRIVATE) && v.TestAttr(Attribute::CONST)) {
        if (v.IsGlobalVarWithInitializer()) {
            auto gv = StaticCast<GlobalVar*>(&v);
            return !gv->IsLocalConst();
        }
        return true;
    }
    return false;
}

void DeadCodeElimination::ReportUnusedGlobalVar(const GlobalVar& globalVar)
{
    if (IsExternalDecl(globalVar)) {
        return;
    }
    if (globalVar.Get<SkipCheck>() == SkipKind::SKIP_DCE_WARNING) {
        return;
    }
    auto gvUsers = globalVar.GetUsers();
    // 1、unused const may have 0 or 1 user.
    // 2、unused 'let' global variable may have 0 or 1 user.
    // 3、unused 'var' global variable has one user and this user must be store
    if (globalVar.TestAttr(Attribute::CONST) || globalVar.TestAttr(Attribute::READONLY)) {
        if (gvUsers.empty()) {
            DiagUnusedCode(
                GetDebugPos(globalVar), DiagKindRefactor::chir_dce_unused_variable, globalVar.GetSrcCodeIdentifier());
        }
    }
    if (gvUsers.size() == 1 && gvUsers[0]->GetExprKind() == ExprKind::STORE) {
        DiagUnusedCode(
            GetDebugPos(globalVar), DiagKindRefactor::chir_dce_unused_variable, globalVar.GetSrcCodeIdentifier());
        return;
    }
}

void DeadCodeElimination::DiagUnusedVariableForParam(const Debug& expr)
{
    auto operand = expr.GetOperand(0);
    auto users = operand->GetUsers();
    // "_" param should not check
    if (operand->GetSrcCodeIdentifier() == "_") {
        return;
    }
    // unused parameter just has 1 user: debug
    if (CheckOneUsers(users)) {
        DiagUnusedVariable(expr);
    }
}

void DeadCodeElimination::DiagUnusedLambdaVariable(const Debug& expr)
{
    auto closureExpr = StaticCast<LocalVar*>(expr.GetOperand(0));
    if (closureExpr->GetExpr()->GetExprKind() == ExprKind::TUPLE) {
        auto realVar = StaticCast<LocalVar*>(closureExpr->GetExpr()->GetOperand(1));
        if (realVar->GetExpr()->GetExprKind() == ExprKind::CLASS_STATIC_CAST) {
            auto typecastVar = StaticCast<LocalVar*>(realVar->GetExpr()->GetOperand(0));
            auto users = typecastVar->GetUsers();
            if (users.back() == realVar->GetExpr()) {
                DiagUnusedVariable(expr);
            }
        } else {
            auto users = realVar->GetUsers();
            if (users.back() == closureExpr->GetExpr()) {
                DiagUnusedVariable(expr);
            }
        }
    }
}
void DeadCodeElimination::DiagUnusedVariableForLocalVar(const Debug& expr, bool isDebug)
{
    auto operand = expr.GetOperand(0);
    auto users = operand->GetUsers();
    // unused 'var' variable have 2 situtation
    // when it has init value, 'var' has 2 users: debug, store
    // when it does not has init value, 'var' has 1 users: debug
    if (!expr.GetResult()->TestAttr(Attribute::READONLY)) {
        if (CheckOneUsers(users) || CheckTwoUsers(users) ||
            (StaticCast<LocalVar*>(operand)->GetDebugExpr() == &expr && CheckAllUsersIsNotUse(*operand, users))) {
            DiagUnusedVariable(expr);
            return;
        }
    } else {
        if (isDebug && CheckTwoUsers(users)) {
            // when use debug option, 'let' variable have 2 users if they are unused：debug, store
            DiagUnusedVariable(expr);
        } else {
            if (StaticCast<LocalVar*>(operand)->GetDebugExpr() == &expr && CheckAllUsersIsNotUse(*operand, users)) {
                // when not use debug option, 'let' variable have 1 users if they are unused：debug, or two 1 debug and
                // 1 store if it is let variable and has an initializer
                DiagUnusedVariable(expr);
            }
        }
    }
}

void DeadCodeElimination::DiagUnusedVariable(const Debug& expr)
{
    auto nodeRange = GetDebugPos(expr);
    if (nodeRange.first && !IsCrossPackage(nodeRange.second.begin, curPkg.GetName(), diag)) {
        diag.DiagnoseRefactor(
            DiagKindRefactor::chir_dce_unused_variable, nodeRange.second, expr.GetSrcCodeIdentifier());
    }
}

void DeadCodeElimination::ReportUnusedLocalVariable(const Expression& expr, bool isDebug)
{
    auto kind = expr.GetExprKind();
    if (kind != ExprKind::DEBUGEXPR) {
        return;
    }
    auto& debugExpr = *StaticCast<Debug*>(&expr);
    auto operand = debugExpr.GetOperand(0);
    if (operand->Get<SkipCheck>() == SkipKind::SKIP_DCE_WARNING ||
        debugExpr.Get<SkipCheck>() == SkipKind::SKIP_DCE_WARNING) {
        return;
    }
    // Can not tell if a Varray variable is unused by the number of users.
    // for example code:
    // let arr9: VArray<Int64, $6> = [0, 1, 2, 3, 4, 5]
    // let size: Int64 = arr9.size
    // The corresponding chir is:
    // %1: VArray<Int64, $6> = VArray(0, 1, 2, 3, 4, 5)
    // [readOnly] %2: Unit = Debug(%1, arr9)
    // %3: Int64 = Constant(6)
    // [readOnly] %4: Unit = Debug(%3, size)
    if (operand->GetType()->IsVArray()) {
        return;
    }
    auto users = operand->GetUsers();
    if (operand->IsParameter()) {
        DiagUnusedVariableForParam(debugExpr);
    } else if (operand->IsLocalVar()) {
        DiagUnusedVariableForLocalVar(debugExpr, isDebug);
    }
}

bool DeadCodeElimination::CheckOneUsers(const std::vector<Expression*>& users) const
{
    // 1 denote that has one user
    return users.size() == 1 && users[0]->GetExprKind() == ExprKind::DEBUGEXPR;
}

bool DeadCodeElimination::CheckTwoUsers(const std::vector<Expression*>& users) const
{
    // 2 denote that has two user
    return users.size() == 2 && users[0]->GetExprKind() == ExprKind::DEBUGEXPR &&
        users[1]->GetExprKind() == ExprKind::STORE;
}

bool DeadCodeElimination::CheckAllUsersIsNotUse(const Value& value, const std::vector<Expression*>& users)
{
    return std::all_of(users.begin(), users.end(), [&value](auto user) {
        if (user->GetExprKind() == ExprKind::LOAD) {
            return user->GetResult()->GetUsers().empty();
        }
        // store is not a use; load is.
        // not including storeelementref here because that may lead to a large scale of testcases adjustment
        if (Store* store = DynamicCast<Store>(user)) {
            if (auto var = DynamicCast<LocalVar>(store->GetLocation())) {
                // while store to function return value is a real usage
                if (var->IsRetValue()) {
                    return false;
                }
            }
            // the stored value is used, only the location is not used by Store
            return store->GetValue() != &value;
        }
        return user->GetExprKind() == ExprKind::DEBUGEXPR;
    });
}

void DeadCodeElimination::ReportUnusedExpression(Expression& expr)
{
    if (CheckUselessExpr(expr, true)) {
        // Some special expression has no users, but should not print warning.
        // for example cangjie code:
        // let x = match (true) {   --------------->`true` has no users, but shoud not print warning.
        //      case _ : (Bool,Int64) => 0
        // }
        if (expr.Get<SkipCheck>() == SkipKind::SKIP_DCE_WARNING) {
            return;
        }
        if (expr.GetResult()->Get<SkipCheck>() == SkipKind::SKIP_DCE_WARNING) {
            return;
        }
        auto res = GetDebugPos(expr);
        if (res.first) {
            if (IsCrossPackage(res.second.begin, curPkg.GetName(), diag)) {
                return;
            }
            if (expr.GetExprKind() == ExprKind::LAMBDA) {
                DiagUnusedCode(res, DiagKindRefactor::chir_dce_unused_function,
                    StaticCast<const Lambda&>(expr).GetSrcCodeIdentifier());
            } else if (auto unary = DynamicCast<const UnaryExpressionBase*>(&expr)) {
                diag.DiagnoseRefactor(DiagKindRefactor::chir_dce_unused_operator,
                    res.second, GetUnaryExprKindLiteral(unary->GetOpKind()));
            } else if (auto binary = DynamicCast<const BinaryExpressionBase*>(&expr)) {
                diag.DiagnoseRefactor(DiagKindRefactor::chir_dce_unused_operator, res.second,
                    GetBinaryExprKindLiteral(binary->GetOpKind()));
            } else {
                diag.DiagnoseRefactor(DiagKindRefactor::chir_dce_unused_expression, res.second);
            }
        }
    }
}

void DeadCodeElimination::UselessExprElimination(const Package& package, bool isDebug) const
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        UselessExprEliminationForFunc(*func, isDebug);
    }
}

namespace {
// genericDecl is not an operand. After a generic Lambda is removed, clear it on
// instantiated Lambdas that still point to the removed node.
void ClearInstantiatedLambdaGenericDecl(Lambda& removed, BlockGroup& body)
{
    Visitor::Visit(body, [&removed](Expression& e) {
        if (e.GetExprKind() == ExprKind::LAMBDA && StaticCast<Lambda*>(&e)->GetGenericDecl() == &removed) {
            StaticCast<Lambda*>(&e)->SetGenericDecl(nullptr);
        }
        return VisitResult::CONTINUE;
    });
}
} // namespace

void DeadCodeElimination::UselessExprEliminationForFunc(const Function& func, bool isDebug) const
{
    std::queue<Expression*> worklist;
    std::unordered_set<Expression*> worklistSet;
    for (auto block : func.GetBody()->GetBlocks()) {
        for (auto expr : block->GetExpressions()) {
            if (CheckUselessExpr(*expr) && worklistSet.find(expr) == worklistSet.end()) {
                worklist.push(expr);
                worklistSet.emplace(expr);
            }
        }
    }

    while (!worklist.empty()) {
        auto expr = worklist.front();
        worklist.pop();
        worklistSet.erase(expr);

        auto ops = expr->GetNonSuccessorOperands();
        Function* topFunc = nullptr;
        if (auto lambda = DynamicCast<Lambda*>(expr); lambda && !lambda->GetGenericTypeParams().empty()) {
            topFunc = lambda->GetTopLevelFunc();
        }
        DumpForDebug(expr, nullptr, isDebug);
        expr->RemoveSelfFromBlock();
        if (topFunc != nullptr) {
            CJC_NULLPTR_CHECK(topFunc->GetBody());
            ClearInstantiatedLambdaGenericDecl(*StaticCast<Lambda*>(expr), *topFunc->GetBody());
        }

        for (auto op : ops) {
            if (!op->IsLocalVar()) {
                continue;
            }
            auto opExpr = StaticCast<LocalVar*>(op)->GetExpr();
            if (CheckUselessExpr(*opExpr) && worklistSet.find(opExpr) == worklistSet.end()) {
                worklist.push(opExpr);
                worklistSet.emplace(opExpr);
            }
        }
    }
}

void DeadCodeElimination::NothingTypeExprElimination(const Package& package, bool isDebug)
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        bool isCommonFunctionWithoutBody = func->TestAttr(Attribute::SKIP_ANALYSIS);
        if (isCommonFunctionWithoutBody) {
            continue; // Nothing to visit
        }
        NothingTypeExprEliminationForFunc(*func->GetBody(), isDebug);
    }
}

namespace {
void CreateNullReturnValue(CHIRBuilder& builder, Block* parent, const BlockGroup& funcBody)
{
    if (auto retVal = GetReturnValue(funcBody)) {
        auto retValTy = GetFuncType(funcBody)->GetReturnType();
        auto null = builder.CreateConstantExpression<NullLiteral>(retValTy, parent);
        parent->AppendExpression(null);
        auto store = builder.CreateExpression<Store>(builder.GetUnitTy(), null->GetResult(), retVal, parent);
        parent->AppendExpression(store);
    }
}

// Region depth at the end of `block`, given `depth` on entry. StartRegion pushes and EndRegion
// pops the innermost frame, mirroring CHIRChecker::CheckStartEndRegionInBlock.
size_t RegionDepthAfterBlock(const Block& block, size_t depth)
{
    for (auto expr : block.GetExpressions()) {
        if (Is<StartRegion>(expr)) {
            ++depth;
        } else if (Is<EndRegion>(expr) && depth > 0) {
            --depth;
        }
    }
    return depth;
}

// Region depth on entry to `target`, computed by a forward walk of this block group's CFG from
// the entry block. Returns 0 when `target` is not reachable, which is the safe answer: an
// unreachable block never runs, so it must not close a region.
//
// A heuristic such as "the entry block has a StartRegion, so a block without an EndRegion still
// needs one" is wrong after SetMemRegion::FlattenExclave. SetRegions inserts EndRegion before
// each Exclave terminator, then FlattenExclave inlines the exclave body into the same block
// group, so the body's blocks sit on a path where the region is already closed. Appending
// another EndRegion there would double-close it: chirWFC rejects the unmatched EndRegion and
// the runtime would call CJ_MCC_EndLocalRegion twice for one region.
size_t RegionDepthAtBlock(const Block& target, const BlockGroup& funcBody)
{
    auto entry = funcBody.GetEntryBlock();
    if (entry == nullptr) {
        return 0;
    }
    std::vector<std::pair<Block*, size_t>> worklist{{entry, 0}};
    std::unordered_map<const Block*, size_t> depthAtEntry;
    while (!worklist.empty()) {
        auto [block, depth] = worklist.back();
        worklist.pop_back();
        if (block == nullptr || block->GetParentBlockGroup() != &funcBody) {
            continue;
        }
        // Every path into a block carries the same depth (chirWFC enforces this), so the first
        // visit is authoritative and revisiting cannot find a new pairing.
        if (!depthAtEntry.emplace(block, depth).second) {
            continue;
        }
        if (block == &target) {
            return depth;
        }
        auto depthOut = RegionDepthAfterBlock(*block, depth);
        for (auto expr : block->GetExpressions()) {
            if (!expr->IsTerminator()) {
                continue;
            }
            for (auto succ : expr->GetSuccessors()) {
                worklist.emplace_back(succ, depthOut);
            }
        }
    }
    return 0;
}

// Close the region on the path ending at `parent` when one is still open there. `cfgBlock` is the
// block whose CFG position determines the depth; it differs from `parent` when `parent` is a
// freshly created block that has no predecessor edge yet.
void AppendEndRegionIfNeeded(CHIRBuilder& builder, Block* parent, const BlockGroup& funcBody, const Block& cfgBlock)
{
    if (parent == nullptr) {
        return;
    }
    // `parent` either is `cfgBlock` or continues the path through it, so account for that block's
    // own StartRegion/EndRegion before deciding.
    // SetRegions inserts one StartRegion per block group entry, so the depth here is 0 or 1.
    if (RegionDepthAfterBlock(cfgBlock, RegionDepthAtBlock(cfgBlock, funcBody)) == 0) {
        return;
    }
    parent->AppendExpression(builder.CreateExpression<EndRegion>(builder.GetUnitTy(), parent));
}

// Return true if there exists a parameter of Nothing type; false otherwise.
bool HandleFuncWithNothingParamter(CHIRBuilder& builder, const BlockGroup& funcBody)
{
    const auto& params = GetFuncParams(funcBody);
    for (auto param : params) {
        if (!param->GetType()->IsNothing()) {
            continue;
        }
        // If the type of parameter is Nothing, this function can never be called.
        // However, we can not delete the function declaration and the function body directly.
        // We choose to modify the function body to exit the function directly.
        // The return value will be set to constant null if the return type is not Void.
        // e.g.
        // func @foo(..., %1: Nothing, ...) : Int64 {
        //      [ret] %0 = Allocate(Int64)
        //      %1: Int64 = Constant(Null)
        //      Store(%1, %0)
        //      Exit()
        // }
        auto entry = funcBody.GetEntryBlock();
        for (auto block : funcBody.GetBlocks()) {
            if (block != entry) {
                block->RemoveSelfFromBlockGroup();
            }
        }
        for (auto expr : entry->GetExpressions()) {
            if (auto debug = Cangjie::DynamicCast<Debug*>(expr);
                debug && debug->GetValue()->IsParameter()) {
                // The original uses disappear with the unreachable body. They do
                // not imply an unused source parameter in this specialization.
                debug->Set<SkipCheck>(SkipKind::SKIP_DCE_WARNING);
                continue;
            }
            if (auto res = expr->GetResult(); res && res == GetReturnValue(funcBody)) {
                continue;
            }
            expr->RemoveSelfFromBlock();
        }
        CreateNullReturnValue(builder, entry, funcBody);
        entry->AppendExpression(builder.CreateTerminator<Exit>(entry));
        if (auto func = param->GetTopLevelFunc()) {
            func->Set<SkipCheck>(SkipKind::SKIP_VIC);
        }
        return true;
    }
    return false;
}

template <typename TApply> void HandleNothingTerminator(CHIRBuilder& builder, TApply* expr, BlockGroup& funcBody)
{
    CJC_ASSERT(Cangjie::Utils::In(expr->GetExprKind(),
        {ExprKind::TRY_APPLY, ExprKind::TRY_INVOKE, ExprKind::TRY_INVOKESTATIC}));
    auto newSuccessBlock = builder.CreateBlock(&funcBody);
    CreateNullReturnValue(builder, newSuccessBlock, funcBody);
    // The new block replaces the TryApply's success edge, so it inherits the region depth on the
    // path through the block that holds the TryApply.
    CJC_NULLPTR_CHECK(expr->GetParentBlock());
    AppendEndRegionIfNeeded(builder, newSuccessBlock, funcBody, *expr->GetParentBlock());
    auto exit = builder.CreateTerminator<Exit>(newSuccessBlock);
    // A Nothing-returning Try* call cannot take its success edge. This block has no
    // Nothing-valued expression for VarInitCheck to recognize, so mark its synthetic Exit.
    exit->Set<SkipCheck>(SkipKind::SKIP_VIC);
    newSuccessBlock->AppendExpression(exit);

    auto oldSuccessBlock = expr->GetSuccessBlock();
    expr->ReplaceOperand(oldSuccessBlock, newSuccessBlock);
}
} // namespace

void DeadCodeElimination::NothingTypeExprEliminationForFunc(BlockGroup& funcBody, bool isDebug)
{
    if (HandleFuncWithNothingParamter(builder, funcBody)) {
        return;
    }
    for (auto block : funcBody.GetBlocks()) {
        bool isNothingIr = false;
        for (auto expr : block->GetExpressions()) {
            if (expr->GetExprKind() == ExprKind::LAMBDA) {
                NothingTypeExprEliminationForFunc(*StaticCast<Lambda*>(expr)->GetBody(), isDebug);
            }
            if (!isNothingIr && expr->GetResult() && expr->GetResultType()->IsNothing() && !expr->IsConstantNull()) {
                if (!expr->IsTerminator()) {
                    isNothingIr = true;
                    continue;
                } else {
                    switch (expr->GetExprKind()) {
                        case ExprKind::TRY_APPLY:
                            HandleNothingTerminator(builder, StaticCast<TryApply*>(expr), funcBody);
                            break;
                        case ExprKind::TRY_INVOKE:
                            HandleNothingTerminator(builder, StaticCast<TryInvoke*>(expr), funcBody);
                            break;
                        case ExprKind::TRY_INVOKESTATIC:
                            HandleNothingTerminator(builder, StaticCast<TryInvokeStatic*>(expr), funcBody);
                            break;
                        default:
#ifndef NDEBUG
                            CJC_ABORT();
#else
                            return;
#endif
                    }
                }
            }
            if (isNothingIr) {
                expr->RemoveSelfFromBlock();
                DumpForDebug(expr, nullptr, isDebug);
            }
        }
        if (isNothingIr) {
            CreateNullReturnValue(builder, block, funcBody);
            AppendEndRegionIfNeeded(builder, block, funcBody, *block);
            block->AppendExpression(builder.CreateTerminator<Exit>(block));
        }
    }
}

void DeadCodeElimination::UnreachableBlockElimination(const Package& package, bool isDebug) const
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        bool isCommonFunctionWithoutBody = func->TestAttr(Attribute::SKIP_ANALYSIS);
        if (isCommonFunctionWithoutBody) {
            continue; // Nothing to visit
        }
        UnreachableBlockEliminationForFunc(*func->GetBody(), isDebug);
    }
}

void DeadCodeElimination::UnreachableBlockElimination(const std::vector<const Function*>& funcs, bool isDebug) const
{
    for (auto& func : funcs) {
        bool isCommonFunctionWithoutBody = func->TestAttr(Attribute::SKIP_ANALYSIS);
        if (isCommonFunctionWithoutBody) {
            continue; // Nothing to visit
        }
        UnreachableBlockEliminationForFunc(*func->GetBody(), isDebug);
    }
}

namespace {
std::optional<Block*> GetBranchTargetSucc(const Branch& branch)
{
    if (!branch.GetCondition()->IsLocalVar()) {
        return std::nullopt;
    }
    auto condExpr = Cangjie::StaticCast<LocalVar*>(branch.GetCondition())->GetExpr();
    if (condExpr->GetExprKind() != ExprKind::CONSTANT) {
        return std::nullopt;
    }
    return Cangjie::StaticCast<Constant*>(condExpr)->GetBoolLitVal() ? branch.GetTrueBlock() : branch.GetFalseBlock();
}

std::optional<Block*> GetMultiBranchTargetSucc(const MultiBranch& branch)
{
    if (!branch.GetCondition()->IsLocalVar()) {
        return std::nullopt;
    }
    auto condExpr = Cangjie::StaticCast<LocalVar*>(branch.GetCondition())->GetExpr();
    if (condExpr->GetExprKind() == ExprKind::NUMERIC_CAST ||
        condExpr->GetExprKind() == ExprKind::CLASS_STATIC_CAST) {
        // Only widening discrete values to the switch representation preserves
        // their literal values. Other numeric casts need constant evaluation.
        auto sourceTy = condExpr->GetOperand(0)->GetType();
        if (condExpr->GetExprKind() == ExprKind::NUMERIC_CAST &&
            (condExpr->GetResult()->GetType()->GetTypeKind() != Type::TypeKind::TYPE_UINT64 ||
                (!sourceTy->IsInteger() && !sourceTy->IsBoolean() && !sourceTy->IsRune()))) {
            return std::nullopt;
        }
        if (!condExpr->GetOperand(0)->IsLocalVar()) {
            return std::nullopt;
        }
        condExpr = Cangjie::StaticCast<LocalVar*>(condExpr->GetOperand(0))->GetExpr();
    }
    if (condExpr->GetExprKind() != ExprKind::CONSTANT) {
        return std::nullopt;
    }

    auto constant = Cangjie::StaticCast<Constant*>(condExpr);
    uint64_t condVal = 0;
    if (constant->IsBoolLit()) {
        condVal = static_cast<uint64_t>(constant->GetBoolLitVal());
    } else if (constant->IsIntLit()) {
        condVal = constant->GetUnsignedIntLitVal();
    } else if (constant->IsRuneLit()) {
        condVal = static_cast<uint64_t>(constant->GetRuneLitVal());
    } else {
        Cangjie::InternalError("Unexpected const val kind");
    }
    auto cases = branch.GetCaseVals();
    for (size_t i = 0; i < cases.size(); ++i) {
        if (condVal == cases[i]) {
            return branch.GetSuccessor(i + 1);
        }
    }
    return branch.GetDefaultBlock();
}
} // namespace

void DeadCodeElimination::UnreachableBlockEliminationForFunc(const BlockGroup& body, bool isDebug) const
{
    auto blocks = body.GetBlocks();
    std::unordered_set<Block*> isUnreachable(blocks.begin(), blocks.end());
    std::queue<Block*> workList;

    auto entryBlock = body.GetEntryBlock();
    workList.push(entryBlock);
    isUnreachable.erase(entryBlock);

    while (!workList.empty()) {
        auto block = workList.front();
        workList.pop();

        for (auto expr : block->GetExpressions()) {
            if (expr->GetExprKind() == ExprKind::LAMBDA) {
                UnreachableBlockEliminationForFunc(*StaticCast<const Lambda*>(expr)->GetBody(), isDebug);
            } else if (expr->GetExprKind() == ExprKind::EXCLAVE) {
                UnreachableBlockEliminationForFunc(*StaticCast<const Exclave*>(expr)->GetBody(), isDebug);
            }
        }

        auto terminator = block->GetTerminator();
        CJC_NULLPTR_CHECK(terminator);

        std::optional<Block*> targetSucc = std::nullopt;
        if (terminator->GetExprKind() == ExprKind::BRANCH) {
            targetSucc = GetBranchTargetSucc(*StaticCast<Branch*>(terminator));
        } else if (terminator->GetExprKind() == ExprKind::MULTIBRANCH) {
            targetSucc = GetMultiBranchTargetSucc(*StaticCast<MultiBranch*>(terminator));
        }
        if (targetSucc.has_value()) {
            auto cond = terminator->GetOperand(0);
            terminator->RemoveSelfFromBlock();
            if (cond->IsLocalVar() && cond->GetUsers().empty()) {
                auto expr = StaticCast<LocalVar*>(cond)->GetExpr();
                expr->RemoveSelfFromBlock();
            }
            DumpForDebug(terminator, nullptr, isDebug);
            block->AppendExpression(builder.CreateTerminator<GoTo>(targetSucc.value(), block));
        }

        auto succs = block->GetSuccessors();
        for (auto succ : succs) {
            if (isUnreachable.find(succ) != isUnreachable.end()) {
                isUnreachable.erase(succ);
                workList.push(succ);
            }
        }
    }

    for (auto block : isUnreachable) {
        block->RemoveSelfFromBlockGroup();
    }
}

void DeadCodeElimination::BreakBranchConnection(const Block& block) const
{
    for (auto pred : block.GetPredecessors()) {
        auto predTerminator = pred->GetTerminator();
        CJC_ASSERT(predTerminator);
        if (predTerminator->GetExprKind() == ExprKind::BRANCH) {
            auto branch = StaticCast<Branch*>(predTerminator);
            CJC_ASSERT(&block == branch->GetFalseBlock());
            auto target = branch->GetTrueBlock();
            auto condition = DynamicCast<LocalVar*>(branch->GetCondition());
            branch->RemoveSelfFromBlock();
            // The condition may be produced by a TryApply that still connects the guard to its successors.
            if (condition && CheckUselessExpr(*condition->GetExpr())) {
                condition->GetExpr()->RemoveSelfFromBlock();
            }
            pred->AppendExpression(builder.CreateTerminator<GoTo>(target, pred));
        } else {
            auto multi = StaticCast<MultiBranch*>(predTerminator);
            CJC_ASSERT(&block == multi->GetDefaultBlock());
            multi->ReplaceOperand(multi->GetSuccessorIndex(0), multi->GetSuccessor(1));
        }
    }
}

void DeadCodeElimination::ClearUnreachableMarkBlock(const Package& package) const
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        bool isCommonFunctionWithoutBody = func->TestAttr(Attribute::SKIP_ANALYSIS);
        if (isCommonFunctionWithoutBody) {
            continue; // Nothing to visit
        }
        ClearUnreachableMarkBlockForFunc(*func->GetBody());
    }
}

void DeadCodeElimination::ClearUnreachableMarkBlockForFunc(const BlockGroup& body) const
{
    for (auto block : body.GetBlocks()) {
        if (!block->TestAttr(Attribute::UNREACHABLE)) {
            for (auto expr : block->GetExpressions()) {
                if (expr->GetExprKind() == ExprKind::LAMBDA) {
                    ClearUnreachableMarkBlockForFunc(*StaticCast<const Lambda*>(expr)->GetBody());
                }
            }
            continue;
        }
        BreakBranchConnection(*block);
        block->RemoveSelfFromBlockGroup();
    }
}

bool DeadCodeElimination::CheckUselessFunc(const Function& func, const GlobalOptions& opts, bool usingReflectPackage)
{
    if (!func.GetUsers().empty()) {
        return false;
    }
    if (func.GetFuncKind() == CHIR::FuncKind::ANNOFACTORY_FUNC) {
        return false;
    }
    if (func.GetIdentifierWithoutPrefix() == USER_MAIN_MANGLED_NAME) {
        return false;
    }
    if (&func == curPkg.GetPackageInitFunc() || &func == curPkg.GetPackageLiteralInitFunc()) {
        // skip package init function
        return false;
    }
    if (func.GetIdentifier().find(STD_CORE_FUTURE_MANGLED_NAME) != std::string::npos) {
        // All func names contains "*_CNat6Future*" is Future related series functions.
        return false;
    }
    if (func.GetIdentifier().find(ANNOTATION_VAR_POSTFIX) != std::string::npos) {
        // annotation var init functions are to be evaluated are removed by const eval
        return false;
    }
    if (func.GetFuncKind() == Cangjie::CHIR::MAIN_ENTRY && !opts.interpreter) {
        // `main()` function should be deleted in the following cases:
        // 1、output is a static or shared library
        // 2、output is an object file and the compilation target is static or shared library
        return opts.outputMode == GlobalOptions::OutputMode::STATIC_LIB ||
            opts.outputMode == GlobalOptions::OutputMode::SHARED_LIB ||
            (opts.outputMode == GlobalOptions::OutputMode::OBJ &&
                opts.compileTarget != GlobalOptions::CompileTarget::EXECUTABLE);
    }
    if (func.IsCFunc() && func.TestAttr(Attribute::PUBLIC)) {
        // C func may use in c code.
        return false;
    }
    if (func.IsVirtualFunc()) {
        // The func is in vtable.
        return false;
    }
    if (func.GetFuncKind() == Cangjie::CHIR::CLASS_CONSTRUCTOR) {
        // should be revised
        return false;
    }
    if (func.GetFuncKind() == Cangjie::CHIR::FINALIZER) {
        // The Finalizer func of a class, can not be removed.
        return false;
    }
    if (usingReflectPackage && !opts.disableReflection && func.TestAttr(Attribute::PUBLIC) &&
        !func.TestAttr(Attribute::NO_REFLECT_INFO)) {
        // public function with reflect info can not be removed.
        return false;
    }
    if (IsExternalDecl(func) && !opts.CompileExecutable()) {
        // external func in lib output mode can not be removed.
        return false;
    }
    return true;
}

// Check whether the block is unreachable.
bool DeadCodeElimination::CheckUselessBlock(const Block& block) const
{
    return !block.IsEntry() && block.GetPredecessors().empty() && !block.TestAttr(Attribute::UNREACHABLE);
}

bool DeadCodeElimination::CheckUselessExpr(const Expression& expr, bool isReportWarning) const
{
    if (expr.GetResult() && !expr.GetResult()->GetUsers().empty()) {
        return false;
    }
    if ((Is<TryUnaryExpression>(expr) || Is<TryBinaryExpression>(expr)) &&
        expr.Get<NeverOverflowInfo>() && isReportWarning) {
        return true;
    }
    if (expr.IsTerminator()) {
        return false;
    }
    if (expr.Get<NeverOverflowInfo>()) {
        return true;
    }
    auto kind = expr.GetExprKind();
    switch (expr.GetExprMajorKind()) {
        case ExprMajorKind::UNARY_EXPR: {
            // Theoretically, this condition can be revised to `unary->GetOverflowStrategy() !=
            // OverflowStrategy::THROWING;` However, we are not sure if there are some redundant THROWING attribute.
            auto unary = StaticCast<const UnaryExpression*>(&expr);
            return kind != ExprKind::NEG || unary->GetOverflowStrategy() != OverflowStrategy::THROWING;
        }
        case ExprMajorKind::BINARY_EXPR: {
            if (kind == ExprKind::MOD || kind == ExprKind::DIV || kind == ExprKind::LSHIFT ||
                kind == ExprKind::RSHIFT) {
                // MOD/DIV may throw div_by_zero exception; LSHIFT/RSHIFT may throw overshift exception.
                return false;
            }
            auto binary = StaticCast<const BinaryExpression*>(&expr);
            if (binary->IsMathematicalOperator()) {
                // all the other arithemetic operations.
                return binary->GetOverflowStrategy() != OverflowStrategy::THROWING;
            }
            return true;
        }
        case ExprMajorKind::MEMORY_EXPR: {
            return kind == ExprKind::LOAD || kind == ExprKind::GET_ELEMENT_REF;
        }
        case ExprMajorKind::STRUCTURED_CTRL_FLOW_EXPR: {
            return kind == ExprKind::LAMBDA;
        }
        case ExprMajorKind::OTHERS: {
            return kind == ExprKind::CONSTANT || kind == ExprKind::TUPLE || kind == ExprKind::FIELD ||
                kind == ExprKind::VARRAY;
        }
        default: {
            CJC_ABORT();
            return false;
        }
    }
}

template <typename... Args>
void DeadCodeElimination::DiagUnusedCode(
    const std::pair<bool, Cangjie::Range>& nodeRange, DiagKindRefactor diagKind, Args&&... args)
{
    if (nodeRange.first && !IsCrossPackage(nodeRange.second.begin, curPkg.GetName(), diag)) {
        diag.DiagnoseRefactor(diagKind, nodeRange.second, args...);
    }
}
}  // namespace Cangjie::CHIR
