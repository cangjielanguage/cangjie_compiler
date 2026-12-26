// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/MutReceiverWriteback.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"
#include "cangjie/Utils/ProfileRecorder.h"

namespace Cangjie::CHIR {
// A mut method must update its original receiver storage even if it throws after
// modifying the receiver. An implicit value/generic-to-interface conversion may
// create a separate boxed copy, so mutating the converted receiver alone does not
// necessarily update that storage. A generic field is not guaranteed to contain a
// reference type: CastToConcrete may box its value payload after instantiation or
// during CodeGen's runtime type dispatch.
//
// Make the copyback explicit in CHIR once during canonicalization, after mut
// wrappers are generated and before later instantiation, devirtualization or inlining
// can rewrite the conversion/call. Later optimizations then preserve ordinary
// CHIR stores, and CodeGen does not need to infer a missing writeback from the
// final call form. Calls inside generated mut wrappers follow the same rule.
namespace {
Value* GetMutReceiver(Expression& expression)
{
    // Invoke/TryInvoke carry MUT on the virtual method. For Apply/TryApply,
    // a known MUT function receives its receiver as the first argument.
    if (auto invoke = DynamicCast<InvokeBase*>(&expression)) {
        return invoke->GetVirtualMethodAttr().TestAttr(Attribute::MUT) ? invoke->GetObject() : nullptr;
    }
    if (auto apply = DynamicCast<ApplyBase*>(&expression)) {
        auto callee = DynamicCast<Function*>(apply->GetCallee());
        auto args = apply->GetArgs();
        if (callee && callee->TestAttr(Attribute::MUT) && !args.empty()) {
            return args.front();
        }
    }
    return nullptr;
}

bool IsMutableValueStorage(const Value& value)
{
    auto type = value.GetType()->StripAllRefs();
    // Concrete immutable values may inherit MUT methods, but their boxes do not mutate the source value.
    // In particular, debug allocations and global constants must not acquire writeback stores.
    return value.GetType()->IsRef() && (type->IsStruct() || type->IsGeneric());
}

Expression* GetExprBeforeClassStaticCasts(Value& value)
{
    auto source = &value;
    while (auto local = DynamicCast<LocalVar*>(source)) {
        auto expression = local->GetExpr();
        auto cast = DynamicCast<ClassStaticCast*>(expression);
        if (!cast) {
            return expression;
        }
        source = cast->GetSourceValue();
    }
    return nullptr;
}

Value* GetReceiverStorage(const FuncCall& call, Value& receiver)
{
    auto expression = GetExprBeforeClassStaticCasts(receiver);
    if (!expression) {
        return nullptr;
    }
    if (expression->GetExprKind() == ExprKind::CAST_TO_CONCRETE) {
        // Keep the original ref<T> while CastToConcrete still connects it to
        // the receiver. Instantiation may later turn this conversion into a box.
        auto cast = StaticCast<CastToConcrete*>(expression);
        auto storage = cast->GetSourceValue();
        return IsMutableValueStorage(*storage) ? storage : nullptr;
    }
    auto box = DynamicCast<Box*>(expression);
    if (!box) {
        return nullptr;
    }
    // An explicit interface conversion has interface ThisType and owns its
    // value copy. Only the implicit conversion of a value-type receiver
    // (including the call inside a default-mut wrapper) needs copyback.
    auto thisType = call.GetThisType();
    if (!thisType || !thisType->StripAllRefs()->IsValueOrGenericType()) {
        return nullptr;
    }
    auto load = DynamicCast<Load*>(GetExprBeforeClassStaticCasts(*box->GetSourceValue()));
    if (!load) {
        return nullptr;
    }
    auto storage = load->GetLocation();
    return IsMutableValueStorage(*storage) ? storage : nullptr;
}
} // namespace

void MutReceiverWriteback::AppendWriteback(
    Value& storage, Value& receiver, Block& block, const DebugLocation& location)
{
    // Read the updated receiver in the storage's value type, e.g. unbox an
    // interface receiver back to its struct type before storing its contents.
    auto [value, conversions] =
        TypeCastOrBoxIfNeeded(receiver, *storage.GetType()->StripAllRefs(), builder, block, location);
    block.AppendExpressions(conversions);
    if (auto local = DynamicCast<LocalVar*>(&storage)) {
        if (auto field = DynamicCast<GetElementRef*>(local->GetExpr())) {
            // Preserve the original enclosing object and field path.
            CreateAndAppendExpression<StoreElementRef>(
                builder, location, builder.GetUnitTy(), value, field->GetBase(), field->GetPath(), &block);
            return;
        }
    }
    if (auto type = DynamicCast<StructType*>(storage.GetType()->StripAllRefs())) {
        // A mut wrapper receives the original struct by reference. Represent its
        // updates as field stores, just like mutations of `this` in its body.
        auto fields = type->GetInstantiatedMemberTys(builder);
        for (size_t i = 0; i < fields.size(); ++i) {
            auto path = std::vector<uint64_t>{i};
            auto field =
                CreateAndAppendExpression<Field>(builder, location, fields[i], value, path, &block)->GetResult();
            CreateAndAppendExpression<StoreElementRef>(
                builder, location, builder.GetUnitTy(), field, &storage, path, &block);
        }
        return;
    }
    CreateAndAppendExpression<Store>(builder, location, builder.GetUnitTy(), value, &storage, &block);
}

Expression* MutReceiverWriteback::CreateTryCall(FuncCall& call, Block& success, Block& error)
{
    auto location = call.GetDebugLocation();
    auto resultType = call.GetResult()->GetType();
    auto parent = call.GetParentBlock();
    if (auto apply = DynamicCast<Apply*>(&call)) {
        auto context = FuncCallContext{.args = apply->GetArgs(),
            .instTypeArgs = apply->GetInstantiatedTypeArgs(), .thisType = apply->GetThisType()};
        return builder.CreateExpression<TryApply>(
            location, resultType, apply->GetCallee(), context, &success, &error, parent);
    }
    auto& invoke = StaticCast<Invoke&>(call);
    auto args = invoke.GetArgs();
    args.erase(args.begin());
    auto context = InvokeCallContext{.method = invoke.GetCallee(), .caller = invoke.GetObject(),
        .funcCallCtx = {.args = args, .instTypeArgs = invoke.GetInstantiatedTypeArgs(),
            .thisType = invoke.GetThisType()}, .overflowStrategy = invoke.GetOverflowStrategy()};
    return builder.CreateExpression<TryInvoke>(location, resultType, context, &success, &error, parent);
}

// Insert one writeback on each exit of the call. The pseudo-CHIR below uses
// WB(storage, receiver) for the conversions and stores emitted by AppendWriteback;
// it is not an additional call. The original receiver conversion is unchanged.
// For a boxed struct S and storage: ref<S>, WB expands to:
//   value: S = UnBoxToValue(receiver)
//   StoreElementRef(Field(value, i), storage, [i])  // for each field i
// If storage is a GetElementRef result, write the converted value to its original
// base/path instead. Other value/generic storage uses Store(value, storage).
//
// For a non-Try call, split its block after the call and introduce explicit
// success/error edges so mutations made before an exception are also copied back:
//
//   Before:                              After:
//   entry:                               entry:
//     receiver = CastToConcrete(storage)   receiver = CastToConcrete(storage)
//     r = Invoke/Apply(...receiver...)     r = TryInvoke/TryApply(...receiver..., success, error)
//     ... use r ...                      success:
//     <original terminator>                WB(storage, receiver)
//                                          GoTo continuation
//                                        error:  // catch all exceptions
//                                          e = GetException()
//                                          caught = BEGIN_CATCH(e)
//                                          WB(storage, receiver)
//                                          RaiseException(caught)
//                                        continuation:
//                                          ... use r ...
//                                          <original terminator>
//
// The receiver can also come from Box(Load(storage)), possibly followed by
// ClassStaticCast. The same control-flow transformation applies in that case.
//
// An existing TryInvoke/TryApply already has both exits. Keep that call and its
// result, and interpose the writeback blocks before its original destinations:
//
//   Before: r = TryInvoke/TryApply(..., oldSuccess, oldError)
//   After:  r = TryInvoke/TryApply(..., success, error)
//           success: WB(storage, receiver); GoTo oldSuccess
//           error:   e = GetException(); caught = BEGIN_CATCH(e)
//                    WB(storage, receiver); RaiseException(caught, oldError)
//
// The normal path continues with the original result. The error path never runs
// the normal continuation: it copies back and propagates the same exception to
// the original handler (or out of the call when no explicit error target existed).
void MutReceiverWriteback::AddWriteback(const ReceiverWriteback& info)
{
    auto& call = *info.call;
    auto parent = call.GetParentBlock();
    auto group = parent->GetParentBlockGroup();
    auto [continuation, originalError] = call.GetSuccessAndErrorBlocks();
    const bool wasTryCall = continuation != nullptr;
    if (!wasTryCall) {
        continuation = builder.CreateBlock(group);
        bool afterCall = false;
        for (auto expression : parent->GetExpressions()) {
            if (expression == &call) {
                afterCall = true;
            } else if (afterCall) {
                expression->MoveTo(*continuation);
            }
        }
    }

    auto success = builder.CreateBlock(group);
    auto error = builder.CreateBlock(group);
    auto location = call.GetDebugLocation();
    AppendWriteback(*info.storage, *info.receiver, *success, location);
    success->AppendExpression(builder.CreateTerminator<GoTo>(location, continuation, success));

    // Intercept every exception only long enough to copy back the changed
    // receiver, then propagate it to the call's original handler or caller.
    error->SetExceptions({});
    auto exceptionType = builder.GetType<RefType>(builder.GetObjectTy());
    auto exception = CreateAndAppendExpression<GetException>(builder, location, exceptionType, error)->GetResult();
    auto caught = CreateAndAppendExpression<Intrinsic>(builder, location, exceptionType,
        IntrisicCallContext{.kind = IntrinsicKind::BEGIN_CATCH, .args = {exception}}, error)->GetResult();
    AppendWriteback(*info.storage, *info.receiver, *error, location);
    if (originalError) {
        error->AppendExpression(builder.CreateTerminator<RaiseException>(location, caught, originalError, error));
    } else {
        error->AppendExpression(builder.CreateTerminator<RaiseException>(location, caught, error));
    }

    if (wasTryCall) {
        // Keep the existing TryApply/TryInvoke and its result. Only insert the
        // cleanup blocks between its successors and the original destinations.
        call.ReplaceOperand(call.GetSuccessorIndex(0), success);
        call.ReplaceOperand(call.GetSuccessorIndex(1), error);
    } else {
        auto replacement = CreateTryCall(call, *success, *error);
        replacement->GetResult()->CopyBaseInfoFrom(*call.GetResult());
        replacement->GetResult()->AppendAttributeInfo(call.GetResult()->GetAttributeInfo());
        call.ReplaceWith(*replacement);
    }
}

MutReceiverWriteback::MutReceiverWriteback(Package& package, CHIRBuilder& builder)
    : package(package), builder(builder)
{
}

void MutReceiverWriteback::Run()
{
    Utils::ProfileRecorder recorder("Canonicalization", "MutReceiverWriteback");
    // Only MUT calls whose converted receiver can be traced back to value/generic
    // storage need writeback. This excludes receivers already passed by reference
    // without a conversion and explicit interface values that own their copies.
    // Collect first so traversal never visits the control flow inserted below.
    std::vector<ReceiverWriteback> writebacks;
    for (auto function : package.GetGlobalFuncsWithBody()) {
        Visitor::Visit(*function, [&](Expression& expression) {
            auto receiver = GetMutReceiver(expression);
            if (!receiver) {
                return VisitResult::CONTINUE;
            }
            auto call = StaticCast<FuncCall*>(&expression);
            if (auto storage = GetReceiverStorage(*call, *receiver)) {
                writebacks.push_back({call, storage, receiver});
            }
            return VisitResult::CONTINUE;
        });
    }
    // Split later calls first so each earlier call moves an already complete
    // continuation, including any Try terminator introduced for a later call.
    for (auto it = writebacks.rbegin(); it != writebacks.rend(); ++it) {
        AddWriteback(*it);
    }
}
} // namespace Cangjie::CHIR
