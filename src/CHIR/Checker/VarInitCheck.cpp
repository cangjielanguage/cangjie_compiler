// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Checker/VarInitCheck.h"

#include <unordered_set>

#include "cangjie/CHIR/Analysis/Engine.h"
#include "cangjie/CHIR/Analysis/MaybeInitAnalysis.h"
#include "cangjie/CHIR/Analysis/Utils.h"
#include "cangjie/Utils/TaskQueue.h"

using namespace Cangjie::CHIR;

namespace {
template <typename Domain, typename AnalysisType>
std::unique_ptr<Results<Domain>> RunInitAnalysis(const Function* func, const ConstructorInitInfo* ctorInitInfo)
{
    auto analysis = std::make_unique<AnalysisType>(func, ctorInitInfo);
    auto engine = Engine<Domain>(func, std::move(analysis));
    auto result = engine.IterateToFixpoint();
    CJC_NULLPTR_CHECK(result);
    return result;
}

const Value* GetVArraySetBase(const Expression& expr)
{
    auto intrinsic = Cangjie::DynamicCast<IntrinsicBase>(&expr);
    if (intrinsic && intrinsic->GetIntrinsicKind() == IntrinsicKind::VARRAY_SET) {
        return intrinsic->GetArgs()[0];
    }
    return nullptr;
}

// In an open class, a static method reference such as `let f = foo` can be lowered to
// InvokeStatic(GetRTTI(this), ...). Only the dynamic type is needed for dispatch.
// Passing this as an ordinary argument is checked separately at the call site.
bool IsRTTIForStaticDispatch(const Expression& expr)
{
    auto rtti = expr.GetResult();
    const auto users = rtti->GetUsers();
    return !users.empty() && std::all_of(users.begin(), users.end(), [rtti](auto user) {
        auto invoke = Cangjie::DynamicCast<InvokeStaticBase*>(user);
        return invoke && invoke->GetRTTIValue() == rtti;
    });
}

/**
 * If any field declared by this class or struct may still be uninitialized, reject the following uses of `this`.
 * 1. Calling an instance method, e.g. `this.read()` or `super.read()`. Constructor delegation
 *    (`this(...)` or `super(...)`) and generated field initializers may use `this` as their receiver.
 * 2. Passing `this` as an ordinary argument, e.g. `consume(this)`, even to a static function.
 * 3. Storing `this` as a value, e.g. `other.obj = this`. In `this.x = 1`, `this` is the destination base,
 *    so the store can initialize the field.
 * 4. Reading or wrapping the whole object, e.g. `Load(this)` for a struct, `(this, 1)` or `Some(this)`.
 *
 * Follow casts to distinguish valid field access or constructor delegation from an illegal use
 * such as an interface method call. CheckMemberUseBeforeInit checks the field itself separately.
 */
const Expression* FindIllegalThisUse(
    const Expression& expr, size_t operandIndex, std::unordered_set<const Expression*>& visited)
{
    switch (expr.GetExprKind()) {
        case ExprKind::DEBUGEXPR:
            return nullptr;
        case ExprKind::GET_RTTI:
            return IsRTTIForStaticDispatch(expr) ? nullptr : &expr;
        case ExprKind::GET_ELEMENT_REF:
        case ExprKind::GET_ELEMENT_BY_NAME:
            return operandIndex == 0 ? nullptr : &expr;
        case ExprKind::STORE:
        case ExprKind::STORE_ELEMENT_REF:
        case ExprKind::STORE_ELEMENT_BY_NAME:
            return operandIndex == 1 ? nullptr : &expr;
        case ExprKind::APPLY:
        case ExprKind::TRY_APPLY: {
            auto apply = Cangjie::StaticCast<const ApplyBase*>(&expr);
            auto callee = Cangjie::DynamicCast<const Function*>(apply->GetCallee());
            // Only the receiver of constructor delegation or a generated field initializer is exempt.
            if (operandIndex == 1 && callee && (callee->IsConstructor() || callee->IsInstanceVarInit())) {
                return nullptr;
            }
            return &expr;
        }
        case ExprKind::CLASS_STATIC_CAST:
        case ExprKind::CAST_TO_CONCRETE:
        case ExprKind::CAST_TO_GENERIC: {
            // Accessing an inherited field or calling super() can require a cast, including
            // CastToConcrete when the parent has concrete type arguments. Check each use of the result.
            if (!visited.insert(&expr).second) {
                return nullptr;
            }
            auto result = expr.GetResult();
            for (auto user : result->GetUsers()) {
                auto operands = user->GetOperands();
                for (size_t i = 0; i < operands.size(); ++i) {
                    if (operands[i] == result) {
                        if (auto illegal = FindIllegalThisUse(*user, i, visited)) {
                            return illegal->GetDebugLocation() == INVALID_LOCATION ? &expr : illegal;
                        }
                    }
                }
            }
            return nullptr;
        }
        default:
            return &expr;
    }
}

Cangjie::Position GetThisUsePosition(const Expression& expr, const Function& initFunc)
{
    auto pos = ToPosition(expr.GetDebugLocation());
    if (!pos.IsZero()) {
        return pos;
    }
    // A struct receiver can be loaded by a compiler-generated Load(this) without a source location.
    if (auto result = expr.GetResult()) {
        for (auto user : result->GetUsers()) {
            auto userPos = ToPosition(user->GetDebugLocation());
            if (user->GetExprKind() != ExprKind::DEBUGEXPR && !userPos.IsZero()) {
                return userPos;
            }
        }
    }
    return ToPosition(initFunc.GetDebugLocation());
}

bool HasNothingTypeExpr(const Block& block)
{
    for (auto expr : block.GetNonTerminatorExpressions()) {
        // Keep this consistent with NothingTypeExprElimination: references and null placeholders
        // do not terminate execution, but evaluating a Nothing value does.
        if (expr->GetResult() && expr->GetResultType()->IsNothing() && !expr->IsConstantNull()) {
            return true;
        }
    }
    return false;
}
} // namespace

VarInitCheck::VarInitCheck(DiagnosticEngine& diag) : diag(diag)
{
}

void VarInitCheck::RunOnPackage(const Package* package, size_t threadNum)
{
    std::vector<Function*> funcs;
    for (auto func : package->GetGlobalFuncsWithBody()) {
        if (func->GetSrcCodeIdentifier().find("__ad_") == std::string::npos &&
            func->GetSrcCodeIdentifier() != STATIC_INIT_FUNC &&
            func->GetIdentifier().find("$Mocked") == std::string::npos &&
            func->GetFuncKind() != FuncKind::INSTANCEVAR_INIT && // only cjnative for cjmp
            func->Get<SkipCheck>() != SkipKind::SKIP_VIC) {
            funcs.emplace_back(func);
        }
    }
    if (funcs.empty()) {
        return;
    }
    if (threadNum == 1) {
        for (auto func : funcs) {
            RunOnFunc(func);
        }
    } else {
        Utils::TaskQueue taskQueue(threadNum);
        for (auto func : funcs) {
            taskQueue.AddTask<void>([this, func]() { return RunOnFunc(func); });
        }
        taskQueue.RunAndWaitForAllTasksCompleted();
    }
}

void VarInitCheck::RunOnFunc(const Function* func)
{
    if (func->TestAttr(Attribute::SKIP_ANALYSIS)) {
        return;
    }
    std::vector<MemberVarInfo> members;
    auto ctorInitInfo = std::make_unique<ConstructorInitInfo>();
    if (func->IsConstructor()) {
        auto customTypeDef = func->GetOuterDeclaredOrExtendedDef();
        CJC_NULLPTR_CHECK(customTypeDef);
        members = customTypeDef->GetAllInstanceVars();
        ctorInitInfo->thisCustomDef = customTypeDef;
        if (customTypeDef->GetCustomKind() == CustomDefKind::TYPE_CLASS) {
            auto classDef = StaticCast<ClassDef*>(customTypeDef);
            ctorInitInfo->localMemberNums = classDef->GetDirectInstanceVarNum();
            // We do a check here as class-Object does not have a super class.
            if (auto superClassDef = classDef->GetSuperClassDef(); superClassDef) {
                ctorInitInfo->superClassDef = superClassDef;
                ctorInitInfo->superMemberNums = members.size() - ctorInitInfo->localMemberNums;
            }
        } else {
            ctorInitInfo->localMemberNums = members.size();
        }
    }

    UseBeforeInitCheck(func, ctorInitInfo.get(), members);
    ReassignInitedLetVarCheck(func, ctorInitInfo.get(), members);
}

void VarInitCheck::UseBeforeInitCheck(
    const Function* func, const ConstructorInitInfo* ctorInitInfo, const std::vector<MemberVarInfo>& members) const
{
    auto result = RunInitAnalysis<MaybeUninitDomain, MaybeUninitAnalysis>(func, ctorInitInfo);
    // Share one traversal of the fixed-point result for expressions and terminators.
    const auto check = [this, func, &members](const MaybeUninitDomain& state, const Expression* expr, auto) {
        // 1. local vars can't be used befored initialized
        if (CheckLocalVarUseBeforeInit(state, *expr)) {
            return;
        }
        if (!func->IsConstructor()) {
            return;
        }
        // For constructor, we check the following rules:
        // 2. when exit the constructor, all member vars must be initialized
        if (expr->GetExprKind() == ExprKind::EXIT) {
            CheckConstructorExit(state, *func, *expr, members);
            return;
        }
        // VisitWith also visits the bodies of generated field initializers, each with its own this.
        auto curFunc = expr->GetTopLevelFunc();
        CJC_NULLPTR_CHECK(curFunc);
        // 3. "this" can't be used before finishing initialization
        CheckThisValueUse(state, *curFunc, *expr);
        // 4. member vars can't be used before finishing initialization
        CheckMemberUseBeforeInit(state, *curFunc, *expr, members);
    };
    result->VisitWith(check, [](const MaybeUninitDomain&, Expression*, size_t) {}, check, func->IsConstructor());
}

bool VarInitCheck::CheckLocalVarUseBeforeInit(const MaybeUninitDomain& state, const Expression& expr) const
{
    const Value* location = nullptr;
    if (auto load = DynamicCast<Load>(&expr)) {
        location = load->GetLocation();
    } else if (auto ref = DynamicCast<GetElementRef>(&expr)) {
        location = ref->GetBase();
        if (location->GetType()->StripAllRefs()->IsReferenceType()) {
            // For class C { public var x: Int64 = 1 }, reading c.x from a local variable c lowers to
            //   %0[c]: C&& = Allocate(C&)          // Local storage for c
            //   ...                                // Some paths may skip the assignment to c
            //   %1: C& = Load(%0)                  // Read the object reference stored in c
            //   %2: Int64& = GetElementRef(%1, 0)  // Get the address of c.x
            //   %3: Int64 = Load(%2)               // Read the value of c.x
            // We track the initialization of %0 and check it when visiting Load(%0).
            // GetElementRef uses the loaded reference %1, so there is no need to check c again.
            return false;
        }
    } else {
        location = GetVArraySetBase(expr);
    }
    if (!location || !state.IsMaybeUninitedAllocation(location).value_or(false)) {
        return false;
    }
    auto identifier = location->GetSrcCodeIdentifier();
    auto builder = diag.DiagnoseRefactor(
        DiagKindRefactor::chir_used_before_initialization, ToPosition(expr.GetDebugLocation()), identifier);
    AddMaybeInitedPosNote(builder, identifier, state.GetMaybeInitedPos(location));
    return true;
}

void VarInitCheck::CheckThisValueUse(
    const MaybeUninitDomain& state, const Function& initFunc, const Expression& expr) const
{
    auto operands = expr.GetOperands();
    for (size_t i = 0; i < operands.size(); ++i) {
        if (operands[i] != initFunc.GetParam(0)) {
            continue;
        }
        if (state.GetMaybeUninitedLocalMembers().empty()) {
            return;
        }
        std::unordered_set<const Expression*> visited;
        if (auto illegal = FindIllegalThisUse(expr, i, visited)) {
            diag.DiagnoseRefactor(
                DiagKindRefactor::chir_illegal_usage_of_member, GetThisUsePosition(*illegal, initFunc), "this");
            return;
        }
    }
}

void VarInitCheck::CheckConstructorExit(const MaybeUninitDomain& state, const Function& func, const Expression& exit,
    const std::vector<MemberVarInfo>& members) const
{
    // Only normal returns from the constructor require all members to be initialized.
    // Skip local functions and synthetic exits from for-in, Nothing expressions and Nothing-returning Try* calls.
    auto block = exit.GetParentBlock();
    auto skip = exit.Get<SkipCheck>();
    if (block->GetParentBlockGroup() != func.GetBody() || skip == SkipKind::SKIP_FORIN_EXIT ||
        skip == SkipKind::SKIP_VIC || HasNothingTypeExpr(*block)) {
        return;
    }
    auto uninitedMembers = state.GetMaybeUninitedLocalMembers();
    if (!uninitedMembers.empty()) {
        RaiseUninitedDefMemberError(state, &func, members, uninitedMembers);
    }
}

namespace {
std::optional<size_t> IsGetElemRefViaDefMember(const Expression& expr, const Parameter& thisArg)
{
    if (expr.GetExprKind() != ExprKind::GET_ELEMENT_REF) {
        return std::nullopt;
    }
    auto getElemRef = Cangjie::StaticCast<const GetElementRef*>(&expr);
    auto location = getElemRef->GetBase();
    if (location == &thisArg) {
        return getElemRef->GetPath()[0];
    } else if (location->IsLocalVar()) {
        auto locExpr = Cangjie::StaticCast<const LocalVar*>(location)->GetExpr();
        return IsGetElemRefViaDefMember(*locExpr, thisArg);
    }
    return std::nullopt;
}
} // namespace

void VarInitCheck::CheckMemberUseBeforeInit(const MaybeUninitDomain& state, const Function& func,
    const Expression& expr, const std::vector<MemberVarInfo>& members) const
{
    if (auto store = DynamicCast<StoreElementRef>(&expr)) {
        CheckStoreToUninitedCustomDefMember(state, &func, store, members);
        return;
    }
    const Value* location = nullptr;
    if (auto load = DynamicCast<Load>(&expr)) {
        location = load->GetLocation();
    } else if (func.IsConstructor() || func.IsInstanceVarInit()) {
        location = GetVArraySetBase(expr);
    }
    // A nested access such as this.a.b requires this.a to be initialized.
    if (auto local = DynamicCast<LocalVar>(location)) {
        if (auto index = IsGetElemRefViaDefMember(*local->GetExpr(), *func.GetParam(0))) {
            CheckUninitedDefMember(state, &expr, members, *index);
        }
    }
}

namespace {
std::optional<size_t> IsStoreViaDefMember(
    const StoreElementRef& store, const Parameter& thisArg, bool shouldBeNested = false)
{
    auto location = store.GetBase();
    // The parameter `shouldBeNested` means if the target of the xxxGetElementRef must be
    // a nested class/struct member.
    if (location == &thisArg && (!shouldBeNested || store.GetPath().size() > 1)) {
        return store.GetPath()[0];
    } else if (location->IsLocalVar()) {
        auto expr = Cangjie::StaticCast<LocalVar*>(location)->GetExpr();
        return IsGetElemRefViaDefMember(*expr, thisArg);
    }
    return std::nullopt;
}
} // namespace

void VarInitCheck::CheckStoreToUninitedCustomDefMember(const MaybeUninitDomain& state, const Function* func,
    const StoreElementRef* store, const std::vector<MemberVarInfo>& members) const
{
    // a)
    // Check if we are assigning values to a nested member of an unitialised class/struct member.
    // note: assigning values to an unitialised member is totally fine.
    // For example:
    // Function @<init>(%ca: CA&)
    // ...
    // %0 = StoreElementRef(%ca, 0, 1)      illegal if %ca.0 has not been initialised
    // ...
    // %1 = GetElementRef(%ca, 1)
    // %2 = StoreGetElementRef(xx, %1, 0)   illegal if %ca.1 has not been initialised
    // ...
    if (auto index = IsStoreViaDefMember(*store, *func->GetParam(0), /* shouldBeNested = */ true)) {
        return CheckUninitedDefMember(state, store, members, index.value());
    }

    // b)
    // Check if we are assigning values to an uninitialised member of the super class, or a nested
    // member of the uninitialised member.
    // For example:
    // Function @<init>(%ca: CA&)
    // ...
    // %0 = StoreElementRef(%ca, 0) or StoreElementRef(%ca, 0, 1)
    // ...
    // illegal if %ca.0 is an uninitialised super member when super() has not been called.
    if (!func->IsClassMethod()) {
        return;
    }
    if (auto index = IsStoreViaDefMember(*store, *func->GetParam(0))) {
        return CheckUninitedDefMember(state, store, members, index.value(), /* onlyCheckSuper = */ true);
    }
}

void VarInitCheck::RaiseUninitedDefMemberError(const MaybeUninitDomain& state, const Function* func,
    const std::vector<MemberVarInfo>& members, const std::vector<size_t>& uninitedMemberIdx) const
{
    // Skip report error when uninitedMember are all common member for CJMP.
    if (std::all_of(uninitedMemberIdx.begin(), uninitedMemberIdx.end(),
        [&members](size_t idx) {
            CJC_ASSERT(idx < members.size());
            auto member = members[idx];
            // Skip COMMON which is just added(not deserialized ones), they may not yet be initialized and it's ok.
            return member.TestAttr(Attribute::COMMON) && !member.TestAttr(Attribute::DESERIALIZED);
        })) {
        return;
    }
    auto builder =
        diag.DiagnoseRefactor(DiagKindRefactor::chir_class_uninitialized_field, ToPosition(func->GetDebugLocation()));
    for (auto idx : uninitedMemberIdx) {
        auto identifier = members[idx].name;
        std::string msg = "in line " + std::to_string(members[idx].loc.GetBeginPos().line) + ", variable '" +
            identifier + "' need to be initialized";
        builder.AddNote(msg);
        AddMaybeInitedPosNote(builder, identifier, state.GetMaybeInitedPos(idx));
    }
}

void VarInitCheck::CheckUninitedDefMember(const MaybeUninitDomain& state, const Expression* expr,
    const std::vector<MemberVarInfo>& members, size_t index, bool onlyCheckSuper) const
{
    auto checkUninitedRes = state.IsMaybeUninitedMember(index);
    if (checkUninitedRes == MaybeUninitDomain::UninitedMemberKind::SUPER_MEMBER) {
        diag.DiagnoseRefactor(DiagKindRefactor::chir_illegal_usage_of_super_member,
            ToPosition(expr->GetDebugLocation()), members[index].name);
    } else if (checkUninitedRes == MaybeUninitDomain::UninitedMemberKind::LOCAL_MEMBER && !onlyCheckSuper) {
        auto identifier = members[index].name;
        auto builder = diag.DiagnoseRefactor(
            DiagKindRefactor::chir_used_before_initialization, ToPosition(expr->GetDebugLocation()), identifier);
        AddMaybeInitedPosNote(builder, identifier, state.GetMaybeInitedPos(index));
    }
}

void VarInitCheck::AddMaybeInitedPosNote(
    DiagnosticBuilder& builder, const std::string& identifier, const std::set<unsigned>& maybeInitedPos) const
{
    if (maybeInitedPos.empty()) {
        return;
    }
    std::stringstream ss;
    ss << "we detected variable '" << identifier << "' is assigned in line ";
    for (auto pos : maybeInitedPos) {
        ss << pos << ", ";
    }
    ss << "but in runtime, these codes might not be executed.";
    builder.AddNote(ss.str());
}

void VarInitCheck::ReassignInitedLetVarCheck(const Function* func, const ConstructorInitInfo* ctorInitInfo,
    const std::vector<MemberVarInfo>& members) const
{
    auto result = RunInitAnalysis<MaybeInitDomain, MaybeInitAnalysis>(func, ctorInitInfo);
    const auto actionBeforeVisitExpr = [this, func, &members](const MaybeInitDomain& state, Expression* expr, size_t) {
        if (expr->GetExprKind() == ExprKind::STORE) {
            auto store = StaticCast<const Store*>(expr);
            auto targetVal = store->GetLocation();
            // check reassign to let-defined local variables;
            if (!targetVal->IsLocalVar()) {
                return;
            }
            if (targetVal->TestAttr(Attribute::READONLY) && state.IsMaybeInitedAllocation(targetVal).value_or(false)) {
                diag.DiagnoseRefactor(DiagKindRefactor::chir_cannot_assign_initialized_let_variable,
                    ToPosition(expr->GetDebugLocation()));
            }
        } else if (expr->GetExprKind() == ExprKind::STORE_ELEMENT_REF) {
            CheckStoreToInitedCustomDefMember(state, func, StaticCast<const StoreElementRef*>(expr), members);
        }
    };
    const auto actionAfterVisitExpr = [](const MaybeInitDomain&, Expression*, size_t) {};
    const auto actionOnTerminator = [](const MaybeInitDomain&, Expression*, std::optional<Block*>) {};

    result->VisitWith(actionBeforeVisitExpr, actionAfterVisitExpr, actionOnTerminator, func->IsConstructor());
}
void VarInitCheck::CheckStoreToInitedCustomDefMember(const MaybeInitDomain& state, const Function* func,
    const StoreElementRef* store, const std::vector<MemberVarInfo>& members) const
{
    // If the function is an initialiser, we will check if it's a StoreElementRef to an unitialised member of the
    // class/struct. If it is, this StoreElementRef is the initialisation operation and legal. Otherwise, we will
    // raise an error.
    if (!func->IsConstructor()) {
        return;
    }
    auto& paths = store->GetPath();
    if (store->GetBase() == func->GetParam(0) && paths.size() == 1) {
        if (members[paths[0]].TestAttr(Attribute::READONLY) &&
            state.IsMaybeInitedMember(paths[0]) != MaybeInitDomain::InitedMemberKind::NA) {
            // this `let-defined` member variable has already been initialised
            diag.DiagnoseRefactor(
                DiagKindRefactor::chir_cannot_assign_initialized_let_variable, ToPosition(store->GetDebugLocation()));
        }
        return;
    }
}
