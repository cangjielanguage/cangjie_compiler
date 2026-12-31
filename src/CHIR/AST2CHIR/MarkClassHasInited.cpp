// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/MarkClassHasInited.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Type/ClassDef.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"
#include "cangjie/Utils/ProfileRecorder.h"

using namespace Cangjie::CHIR;

MarkClassHasInited::MarkClassHasInited(CHIRBuilder& builder)
    : builder(builder)
{
}

void MarkClassHasInited::AddHasInitedFlagToClassDef(ClassDef& classDef)
{
    // Older cjo still stores `$hasInited` for Java/ObjC classes, because it used to be an AST member.
    // Skip those so an imported class does not get a second field.
    for (auto& var : classDef.GetDirectInstanceVars()) {
        if (var.name == Cangjie::HAS_INITED_IDENT) {
            return;
        }
    }
    auto attributeInfo = AttributeInfo();
    attributeInfo.SetAttr(Attribute::NO_REFLECT_INFO, true);
    attributeInfo.SetAttr(Attribute::COMPILER_ADD, true);
    attributeInfo.SetAttr(Attribute::PRIVATE, true);
    classDef.AddInstanceVar(MemberVarInfo{
        .name = Cangjie::HAS_INITED_IDENT,
        .type = builder.GetBoolTy(),
        .attributeInfo = attributeInfo,
        .outerDef = &classDef
    });
}

void MarkClassHasInited::AddGuardToFinalizer(ClassDef& classDef)
{
    auto finalizer = classDef.GetFinalizer();
    if (!finalizer || !finalizer->IsFuncWithBody()) {
        // the finalizer may be an imported function when:
        // 1. incremental compilation
        // 2. class is imported
        return;
    }
    /*
        class CA {
            var hasInited: Bool
            ~init() {
                if (!hasInited) {
                    return;
                }
                ...
            }
        }
    */
    auto block = builder.CreateBlock(finalizer->GetBody());
    auto thisArg = finalizer->GetParam(0);
    CJC_NULLPTR_CHECK(thisArg);
    auto boolTy = builder.WithModal(builder.GetBoolTy(), thisArg->GetType()->StripAllRefs()->GetModalInfo());
    auto path = std::vector<std::string>{ Cangjie::HAS_INITED_IDENT };
    auto ref = builder.CreateExpression<GetElementByName>(builder.GetType<RefType>(boolTy), thisArg, path, block);
    auto load = builder.CreateExpression<Load>(boolTy, ref->GetResult(), block);

    auto entry = finalizer->GetEntryBlock();
    auto exit = builder.CreateBlock(finalizer->GetBody());
    exit->AppendExpression(builder.CreateTerminator<Exit>(exit));
    auto cond = builder.CreateTerminator<Branch>(load->GetResult(), entry, exit, block);
    block->AppendExpressions({ref, load, cond});
    finalizer->GetBody()->SetEntryBlock(block);
}

void MarkClassHasInited::AssignHasInitedFlagToFalseInConstructorHead(Function& constructor)
{
    /*
        class CA {
            var hasInited: Bool
            init() {
                hasInited = false
                ...
            }
        }
    */
    auto thisArg = constructor.GetParam(0);
    CJC_NULLPTR_CHECK(thisArg);
    auto boolTy = builder.WithModal(builder.GetBoolTy(), thisArg->GetType()->StripAllRefs()->GetModalInfo());
    auto entry = constructor.GetEntryBlock();
    auto falseVal = builder.CreateConstantExpression<BoolLiteral>(boolTy, entry, false);
    auto path = std::vector<std::string>{ Cangjie::HAS_INITED_IDENT };
    auto storeRef =
        builder.CreateExpression<StoreElementByName>(builder.GetUnitTy(), falseVal->GetResult(), thisArg, path, entry);
    entry->InsertExprIntoHead(*storeRef);
    entry->InsertExprIntoHead(*falseVal);
}

void MarkClassHasInited::AssignHasInitedFlagToFalseAfterDelegation(Function& constructor)
{
    /*
     * For a class with a finalizer, a delegated constructor can succeed while its caller still fails:
     *   class D {
     *       var a: Int64
     *
     *       init(x: Int64) { a = x }
     *       init() {
     *           this(1)
     *           throw Exception("boom")
     *       }
     *       ~init() { println(a) }
     *   }
     *
     * Both constructors use the same object and hasInited flag. The inner constructor's normal exit
     * sets the flag to true, but the outer constructor is still running. Reset it after delegation so
     * an exception from the outer constructor cannot leave this failed construction eligible for finalization.
     *
     * Schematic CHIR for the outer constructor (constant definitions omitted), before this reset:
     *   StoreElementByName(false, %this, hasInited)
     *   Apply(@D.init(Int64), %this, 1) // The inner constructor stores true before returning.
     *   Raise(%error)                  // The flag incorrectly remains true.
     * After inserting the reset:
     *   StoreElementByName(false, %this, hasInited)
     *   Apply(@D.init(Int64), %this, 1)
     *   StoreElementByName(false, %this, hasInited)
     *   Raise(%error)                  // The finalizer guard skips the user body.
     * If the outer constructor instead exits normally, its normal-exit store sets the flag to true again.
     */
    auto thisArg = constructor.GetParam(0);
    auto boolTy = builder.WithModal(builder.GetBoolTy(), thisArg->GetType()->StripAllRefs()->GetModalInfo());
    for (auto block : constructor.GetBody()->GetBlocks()) {
        for (auto expr : block->GetExpressions()) {
            auto call = DynamicCast<ApplyBase*>(expr);
            if (!call) {
                continue;
            }
            auto callee = DynamicCast<Function*>(call->GetCallee());
            auto args = call->GetArgs();
            // Only this(...) delegates construction of this object; exclude super(...) and other instances.
            if (!callee || !callee->IsConstructor() || args.empty() || args.front() != thisArg ||
                callee->GetParentCustomTypeDef() != constructor.GetParentCustomTypeDef()) {
                continue;
            }
            auto success = DynamicCast<TryApply*>(call);
            auto target = success ? success->GetSuccessBlock() : block;
            auto falseVal = builder.CreateConstantExpression<BoolLiteral>(boolTy, target, false);
            auto path = std::vector<std::string>{Cangjie::HAS_INITED_IDENT};
            auto store = builder.CreateExpression<StoreElementByName>(
                builder.GetUnitTy(), falseVal->GetResult(), thisArg, path, target);
            if (success) {
                // TryApply terminates its block: reset on the success edge, before the outer body resumes.
                target->InsertExprIntoHead(*store);
                target->InsertExprIntoHead(*falseVal);
            } else {
                // Apply returns in the same block, so insert the reset immediately after the call.
                falseVal->MoveAfter(call);
                store->MoveAfter(falseVal);
            }
        }
    }
}

void MarkClassHasInited::AssignHasInitedFlagToTrueInConstructorExit(Function& constructor)
{
    /*
        class CA {
            var hasInited: Bool
            init() {
                ...
                if (xxx) {
                    ...
                    hasInited = true
                }
                hasInited = true
            }
        }
    */
    auto thisArg = constructor.GetParam(0);
    CJC_NULLPTR_CHECK(thisArg);
    auto boolTy = builder.WithModal(builder.GetBoolTy(), thisArg->GetType()->StripAllRefs()->GetModalInfo());
    Visitor::Visit(constructor, [&](Expression& expr) {
        // Exclave bodies still contain constructor exits before memory-region lowering.
        // A lambda's exit returns from the lambda, not from the constructor.
        if (expr.GetExprKind() == ExprKind::LAMBDA) {
            return VisitResult::SKIP;
        }
        if (expr.GetExprKind() != ExprKind::EXIT) {
            return VisitResult::CONTINUE;
        }
        auto block = expr.GetParentBlock();
        auto trueVal = builder.CreateConstantExpression<BoolLiteral>(boolTy, block, true);
        trueVal->MoveBefore(&expr);
        auto path = std::vector<std::string>{ Cangjie::HAS_INITED_IDENT };
        auto storeRef =
            builder.CreateExpression<StoreElementByName>(builder.GetUnitTy(), trueVal->GetResult(), thisArg, path, block);
        storeRef->MoveBefore(&expr);
        return VisitResult::CONTINUE;
    });
}

void MarkClassHasInited::RunOnPackage(const Package& package)
{
    /**
     * To prevent any use-before-intialisation behaviour, we add a member variable
     * `hasInited` to indicate if this class has been initialised. The finalizer of
     * the class won't execute if the flag is false.
     *
     *  class CA {                              class CA {
     *      var x: Int64                            var x: Int64
     *      init() {                                var hasInited: Bool
     *          throw Exception()       ==>         init() {
     *      }                                           hasInited = false
     *      ~init() {                                   throw Exception()
     *          println(x)  // illegal                  hasInited = true
     *      }                                       }
     *  }                                           ~init() {
     *                                                  if (hasInited) {
     *                                                      println(x)      // won't be executed
     *                                                  }
     *                                              }
     */

    Utils::ProfileRecorder recorder("Canonicalization", "MarkClassHasInited");
    for (auto classDef : package.GetAllClassDef()) {
        if (classDef->GetFinalizer() == nullptr) {
            continue;
        }
        AddHasInitedFlagToClassDef(*classDef);
        for (auto func : classDef->GetMethods()) {
            if (!func->IsConstructor() || !func->IsFuncWithBody()) {
                continue;
            }
            AssignHasInitedFlagToFalseInConstructorHead(*func);
            AssignHasInitedFlagToFalseAfterDelegation(*func);
            AssignHasInitedFlagToTrueInConstructorExit(*func);
        }

        AddGuardToFinalizer(*classDef);
    }
}
