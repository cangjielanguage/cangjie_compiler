// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/AST/Utils.h"
#include "cangjie/CHIR/AST2CHIR/TranslateASTNode/Translator.h"
#include "cangjie/CHIR/AST2CHIR/Utils.h"
#include "cangjie/CHIR/Utils/ConstantUtils.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/Mangle/CHIRManglingUtils.h"

using namespace Cangjie::AST;
using namespace Cangjie::CHIR;
using namespace Cangjie;

Translator::LeftValueInfo Translator::TranslateThisOrSuperRefAsLeftValue(const AST::RefExpr& refExpr)
{
    CJC_ASSERT(refExpr.isThis || refExpr.isSuper);
    auto curFunc = GetCurrentFunc();
    CJC_ASSERT(curFunc);
    auto thisParam = GetImplicitThisParam();
    if (refExpr.isSuper) {
        auto superTy = TranslateType(refExpr.GetTy());
        auto loc = TranslateLocation(refExpr);
        thisParam = TypeCastOrBoxIfNeeded(*thisParam, *superTy, loc);
    }
    return LeftValueInfo(thisParam, {});
}

Translator::LeftValueInfo Translator::TranslateStructMemberVarRefAsLeftValue(const AST::RefExpr& refExpr) const
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target->astKind == ASTKind::VAR_DECL);
    CJC_ASSERT(target->outerDecl->astKind == ASTKind::STRUCT_DECL);

    auto implicitThis = GetImplicitThisParam();
    auto name = StaticCast<VarDecl*>(target)->identifier.Val();
    CJC_ASSERT(!name.empty());
    return LeftValueInfo(implicitThis, {name});
}

Translator::LeftValueInfo Translator::TranslateClassMemberVarRefAsLeftValue(const AST::RefExpr& refExpr)
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target->astKind == ASTKind::VAR_DECL);
    CJC_ASSERT(target->outerDecl->astKind == ASTKind::CLASS_DECL);

    auto implicitThis = GetImplicitThisParam();
    CJC_ASSERT(implicitThis->GetType()->IsReferenceTypeWithRefDims(1));
    // Start name lookup at the resolved declaration, as for this.x. A subclass may hide the field.
    auto thisTy = implicitThis->GetType()->StripAllRefs();
    auto ownerTy = builder.WithModal(TranslateType(target->outerDecl->GetTy()), thisTy->GetModalInfo());
    implicitThis = CastToMemberOwner(*implicitThis, *ownerTy);
    auto name = StaticCast<VarDecl*>(target)->identifier.Val();
    CJC_ASSERT(!name.empty());
    return LeftValueInfo(implicitThis, {name});
}

Translator::LeftValueInfo Translator::TranslateEnumMemberVarRef(const AST::RefExpr& refExpr)
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target->astKind == ASTKind::VAR_DECL);
    CJC_ASSERT(target->outerDecl->astKind == ASTKind::ENUM_DECL);
    CJC_ASSERT(target->TestAttr(AST::Attribute::ENUM_CONSTRUCTOR));
    auto loc = TranslateLocation(refExpr);

    // polish here
    auto enumType = StaticCast<EnumType*>(chirTy.TranslateType(refExpr.GetTy()));
    uint64_t enumId = GetEnumCtorId(*target);
    auto enumTy = StaticCast<EnumTy*>(refExpr.DataTy());
    auto selectorTy = GetSelectorType(*enumTy);
    if (enumTy->decl->hasArguments) {
        std::vector<Value*> args;
        if (selectorTy->IsBoolean()) {
            auto boolExpr = CreateAndAppendConstantExpression<BoolLiteral>(
                selectorTy, *currentBlock, static_cast<bool>(enumId));
            args.emplace_back(boolExpr->GetResult());
        } else {
            auto intExpr = CreateAndAppendConstantExpression<IntLiteral>(selectorTy, *currentBlock, enumId);
            args.emplace_back(intExpr->GetResult());
        }
        auto tupleExpr = CreateAndAppendExpression<Tuple>(loc, enumType, args, currentBlock);
        return LeftValueInfo(tupleExpr->GetResult(), {});
    } else {
        auto intExpr = CreateAndAppendConstantExpression<IntLiteral>(loc, selectorTy, *currentBlock, enumId);
        auto castedIntExpr = TypeCastOrBoxIfNeeded(*intExpr->GetResult(), *enumType, loc);
        return LeftValueInfo(castedIntExpr, {});
    }
}

Translator::LeftValueInfo Translator::TranslateVarRefAsLeftValue(const AST::RefExpr& refExpr)
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target);
    CJC_ASSERT(target->astKind == AST::ASTKind::VAR_DECL || target->astKind == AST::ASTKind::FUNC_PARAM);

    // Case 1: non static member variable
    if (target->outerDecl != nullptr && !target->TestAttr(AST::Attribute::STATIC)) {
        // Case 2.1: non static member variable in struct
        if (target->outerDecl->astKind == AST::ASTKind::STRUCT_DECL) {
            return TranslateStructMemberVarRefAsLeftValue(refExpr);
        }
        // Case 2.2: non static member variable in class
        if (target->outerDecl->astKind == AST::ASTKind::CLASS_DECL) {
            return TranslateClassMemberVarRefAsLeftValue(refExpr);
        }
        // Case 2.3: case variable in enum
        if (target->outerDecl->astKind == AST::ASTKind::ENUM_DECL) {
            return TranslateEnumMemberVarRef(refExpr);
        }
    }

    // Case 2: global var, static member var, local var, func param
    auto val = GetSymbolTable(*target);
    return LeftValueInfo(val, {});
}

Translator::LeftValueInfo Translator::TranslateRefExprAsLeftValue(const AST::RefExpr& refExpr)
{
    // Case 1: `this` or `super`
    if (refExpr.isThis || refExpr.isSuper) {
        return TranslateThisOrSuperRefAsLeftValue(refExpr);
    }
    // Case 2: variable
    auto target = refExpr.ref.target;
    CJC_ASSERT(target);
    if (target->astKind == AST::ASTKind::VAR_DECL || target->astKind == AST::ASTKind::FUNC_PARAM) {
        return TranslateVarRefAsLeftValue(refExpr);
    }
    CJC_ABORT();
    return LeftValueInfo(nullptr, {});
}

Value* Translator::TranslateThisOrSuperRef(const AST::RefExpr& refExpr)
{
    CJC_ASSERT(refExpr.isThis || refExpr.isSuper);
    auto loc = TranslateLocation(refExpr);
    auto thisLeftValueInfo = TranslateThisOrSuperRefAsLeftValue(refExpr);
    CJC_ASSERT(thisLeftValueInfo.path.empty());
    auto thisLeftValueBase = thisLeftValueInfo.base;
    auto thisLeftValueBaseTy = thisLeftValueInfo.base->GetType();
    CJC_ASSERT(GetRefDims(*thisLeftValueBaseTy) <= 1);
    if (thisLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(1)) {
        auto loadThis = CreateAndAppendExpression<Load>(
            loc, StaticCast<RefType*>(thisLeftValueBaseTy)->GetBaseType(), thisLeftValueBase, currentBlock);
        return loadThis->GetResult();
    }
    return thisLeftValueBase;
}

Value* Translator::TranslateVarRef(const AST::RefExpr& refExpr)
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target);
    CJC_ASSERT(target->astKind == AST::ASTKind::VAR_DECL || target->astKind == AST::ASTKind::FUNC_PARAM);
    auto loc = TranslateLocation(refExpr);

    auto varLeftValueInfo = TranslateVarRefAsLeftValue(refExpr);
    auto varLeftValueBase = varLeftValueInfo.base;
    auto varLeftValueBaseTy = varLeftValueInfo.base->GetType();

    // Case 1 non static member variables
    if (target->outerDecl != nullptr && !target->TestAttr(AST::Attribute::STATIC)) {
        auto path = varLeftValueInfo.path;

        // Case 1.1: non static member variables in struct or class
        if (target->outerDecl->astKind == AST::ASTKind::STRUCT_DECL ||
            target->outerDecl->astKind == AST::ASTKind::CLASS_DECL) {
            auto thisCustomType = StaticCast<CustomType*>(varLeftValueBaseTy->StripAllRefs());
            CJC_ASSERT(varLeftValueBaseTy->IsReferenceTypeWithRefDims(1) ||
                varLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(1) ||
                varLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(0));
            if (varLeftValueBaseTy->IsReferenceTypeWithRefDims(1) ||
                varLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(1)) {
                auto getMemberRef =
                    CreateGetElementRefWithPath(loc, varLeftValueBase, path, currentBlock, *thisCustomType);
                auto memberType = StaticCast<RefType*>(getMemberRef->GetType())->GetBaseType();
                auto loadMemberValue = CreateAndAppendExpression<Load>(loc, memberType, getMemberRef, currentBlock);
                return loadMemberValue->GetResult();
            } else if (varLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(0)) {
                auto memberType = GetInstMemberTypeByName(*thisCustomType, path, builder);
                auto getField =
                    CreateAndAppendExpression<FieldByName>(loc, memberType, varLeftValueBase, path, currentBlock);
                return getField->GetResult();
            }
        }
        // Case 1.2: variable case in enum
        if (target->outerDecl->astKind == AST::ASTKind::ENUM_DECL) {
            CJC_ASSERT(path.empty());
            return varLeftValueBase;
        }
    }
    // Case 2: global var, static member var, local var, func param
    CJC_ASSERT(varLeftValueInfo.path.empty());
    if (varLeftValueBaseTy->IsReferenceTypeWithRefDims(CLASS_REF_DIM) ||
        varLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(1)) {
        auto loadVarRightValue = CreateAndAppendExpression<Load>(
            loc, StaticCast<RefType*>(varLeftValueBaseTy)->GetBaseType(), varLeftValueBase, currentBlock);
        return loadVarRightValue->GetResult();
    }
    CJC_ASSERT(varLeftValueBaseTy->IsReferenceTypeWithRefDims(1) ||
        varLeftValueBaseTy->IsValueOrGenericTypeWithRefDims(0));
    return varLeftValueBase;
}

InvokeCallContext Translator::GenerateInvokeCallContext(const InstCalleeInfo& instFuncInfo, Value& caller,
    const std::vector<Value*>& args, const OverflowStrategy strategy)
{
    CJC_NULLPTR_CHECK(instFuncInfo.originalFuncDecl);
    auto method = StaticCast<Function*>(GetSymbolTable(*instFuncInfo.originalFuncDecl));
    // the overflow strategy is NA in mock case, of course, it's a wrong choice, we have to use SATURATING as default
    // we choose SATURATING because SATURATING and NA are same in `OverflowStrategyPrefix`
    auto tempStrategy = strategy == OverflowStrategy::NA ? OverflowStrategy::SATURATING : strategy;
    return InvokeCallContext {
        .method = method,
        .caller = &caller,
        .funcCallCtx = FuncCallContext {
            .args = args,
            .instTypeArgs = instFuncInfo.instantiatedTypeArgs,
            .thisType = instFuncInfo.thisType
        },
        .overflowStrategy = IsOverflowOpCall(*instFuncInfo.originalFuncDecl) ? tempStrategy : OverflowStrategy::NA
    };
}

Value* Translator::WrapMemberMethodByLambda(
    const AST::FuncDecl& funcDecl, const InstCalleeInfo& instFuncType, Value* thisObj)
{
    // create Lambda
    auto topLevelFunc = currentBlock->GetTopLevelFunc();
    CJC_NULLPTR_CHECK(topLevelFunc);
    auto lambdaMangledName =
        CHIRMangling::GenerateLambdaFuncMangleName(*topLevelFunc, lambdaWrapperIndex++);
    auto lambdaParamTypes = instFuncType.instParamTys;
    if (thisObj != nullptr) {
        lambdaParamTypes.erase(lambdaParamTypes.begin());
    }
    auto lambdaType = builder.GetType<FuncType>(lambdaParamTypes, instFuncType.instRetTy);
    Lambda* lambda = CreateAndAppendExpression<Lambda>(
        lambdaType, lambdaType, currentBlock, false, lambdaMangledName, funcDecl.identifier);
    if (AST::HasModifier(funcDecl.modifiers, TokenKind::EXCLAVE)) {
        lambda->EnableAttr(Attribute::EXCLAVE);
    }
    
    // init body
    auto lambdaBlockGroup = builder.CreateBlockGroup(*topLevelFunc);
    lambda->InitBody(*lambdaBlockGroup);
    auto entry = builder.CreateBlock(lambdaBlockGroup);
    lambdaBlockGroup->SetEntryBlock(entry);
    
    // create parameter
    for (auto paramTy : lambdaParamTypes) {
        builder.CreateParameter(paramTy, INVALID_LOCATION, *lambda);
    }

    // create return value
    auto lambdaRetType = instFuncType.instRetTy;
    auto retVal = CreateAndAppendExpression<Allocate>(
        INVALID_LOCATION, builder.GetType<RefType>(lambdaRetType), lambdaRetType, entry)->GetResult();
    lambda->SetReturnValue(*retVal);

    // create lambda body
    auto currentBlockBackup = currentBlock;
    currentBlock = entry;
    auto lambdaArgs = lambda->GetParams();
    std::vector<Value*> args{lambdaArgs.begin(), lambdaArgs.end()};
    Value* ret = nullptr;
    if (instFuncType.isVirtualFuncCall) {
        if (funcDecl.TestAttr(AST::Attribute::STATIC)) {
            // InvokeStatic
            CJC_ASSERT(thisObj == nullptr);
            Value* rtti = nullptr;
            if (instFuncType.thisType->StripAllRefs()->IsThis() && !topLevelFunc->TestAttr(Attribute::STATIC)) {
                // The lambda captures the receiver so inherited static method
                // references use the same dynamic calling type as direct calls.
                rtti = CreateAndAppendExpression<GetRTTI>(
                    builder.GetUnitTy(), GetImplicitThisParam(), currentBlock)->GetResult();
            } else {
                rtti = CreateAndAppendExpression<GetRTTIStatic>(
                    builder.GetUnitTy(), instFuncType.thisType->StripAllRefs(), currentBlock)->GetResult();
            }
            auto invokeInfo = GenerateInvokeCallContext(instFuncType, *rtti, args);
            ret = CreateAndAppendExpression<InvokeStatic>(lambdaRetType, invokeInfo, currentBlock)->GetResult();
        } else {
            // Invoke
            CJC_NULLPTR_CHECK(thisObj);
            auto invokeInfo = GenerateInvokeCallContext(instFuncType, *thisObj, args);
            ret = CreateAndAppendExpression<Invoke>(lambdaRetType, invokeInfo, currentBlock)->GetResult();
        }
    } else {
        // Apply
        if (thisObj != nullptr) {
            auto objExpectedType = AddRefIfFuncIsMutOrClass(*instFuncType.instParentCustomTy, funcDecl, builder);
            args.insert(args.begin(), TransformThisType(*thisObj, *objExpectedType, *lambda));
        }
        CJC_ASSERT(args.size() == instFuncType.instParamTys.size());
        auto callee = GetSymbolTable(funcDecl);
        auto funcCallContext = FuncCallContext {
            .args = args,
            .instTypeArgs = instFuncType.instantiatedTypeArgs,
            .thisType = instFuncType.thisType
        };
        ret = CreateAndAppendExpression<Apply>(
            instFuncType.instRetTy, callee, funcCallContext, currentBlock)->GetResult();
    }
    CreateAndAppendWrappedStore(*ret, *retVal);
    CreateAndAppendTerminator<Exit>(currentBlock);
    currentBlock = currentBlockBackup;
    return lambda->GetResult();
}

Value* Translator::TranslateMemberFuncRef(const AST::RefExpr& refExpr)
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target->astKind == ASTKind::FUNC_DECL);
    Value* thisObj = nullptr;
    if (!target->TestAttr(AST::Attribute::STATIC)) {
        thisObj = GetImplicitThisParam();
    }
    auto instFuncType = GetInstCalleeInfoFromRefExpr(refExpr);
    if (!instFuncType.isVirtualFuncCall && target->TestAttr(AST::Attribute::STATIC)) {
        // just a shotcut, we can use `GetInstantiateValue` instead of `Lambda`
        auto targetFunc = GetSymbolTable(*target);
        return TranslateGlobalOrLocalFuncRef(refExpr, *targetFunc);
    } else {
        return WrapMemberMethodByLambda(*StaticCast<FuncDecl*>(target), instFuncType, thisObj);
    }
}

static void SubstituteOuterDeclaredTypes(const Function& originalFunc, const CustomTypeDef& parentCustomDef,
    CHIRBuilder& builder, std::vector<CHIR::Type*>& outerDeclaredTypes)
{
    auto originCustomDef = originalFunc.GetParentCustomTypeDef();
    CJC_NULLPTR_CHECK(originCustomDef);
    if (originCustomDef == &parentCustomDef) {
        return;
    }
    // A member may come from an indirect parent interface: for B<T> <: I<Int32, T>,
    // substitute I's declared parameters with Int32 and T before instantiating the function.
    std::unordered_map<const GenericType*, CHIR::Type*> instMap;
    GetInstMapFromCustomDefAndParent(parentCustomDef, instMap, builder);
    for (size_t i = 0; i < originCustomDef->GetGenericTypeParams().size(); ++i) {
        if (!outerDeclaredTypes[i]->IsGeneric()) {
            continue;
        }
        auto found = instMap.find(StaticCast<GenericType*>(outerDeclaredTypes[i]));
        if (found != instMap.end()) {
            outerDeclaredTypes[i] = found->second;
        }
    }
}

Value* Translator::TranslateGlobalOrLocalFuncRef(const AST::NameReferenceExpr& refExpr, Value& originalFunc)
{
    if (originalFunc.IsLocalVar() && !refExpr.instTys.empty()) {
        // Capture an instantiated callable, rather than a polymorphic local
        // function that would leave GetInstantiateValue behind after lifting.
        auto funcTy = StaticCast<FuncType*>(TranslateType(refExpr.GetTy()));
        auto decl = StaticCast<AST::FuncDecl*>(refExpr.GetTarget());
        auto info = InstCalleeInfo{
            .instParentCustomTy = nullptr,
            .thisType = nullptr,
            .instParamTys = funcTy->GetParamTypes(),
            .instRetTy = funcTy->GetReturnType(),
            .instantiatedTypeArgs = TranslateASTTypes(refExpr.instTys),
            .isVirtualFuncCall = false,
            .originalFuncDecl = decl
        };
        return WrapMemberMethodByLambda(*decl, info, nullptr);
    }
    auto outerDeclaredTypes = GetOutDefDeclaredTypes(originalFunc);
    // 1. get inst types of outer custom type from current func's parent type
    if (originalFunc.IsFunc() && StaticCast<Function*>(&originalFunc)->IsMemberFunc() &&
        GetCurrentFunc() && GetCurrentFunc()->GetParentCustomTypeDef() != nullptr) {
        SubstituteOuterDeclaredTypes(*StaticCast<Function*>(&originalFunc),
            *GetCurrentFunc()->GetParentCustomTypeDef(), builder, outerDeclaredTypes);
    }
    // 2. get func inst types from AST
    std::vector<Type*> instArgs;
    /** cj code like:
     * class A<T1> {
     *     func foo<T2>() {
     *         func goo<T3>() {}
     *         var x = goo<Bool>  ==> create `GetInstantiateValue(goo, T1, T2, Bool)`
     *     }
     * }
    */
    // emplace back `T1` and `T2`
    CJC_ASSERT(outerDeclaredTypes.size() >= refExpr.instTys.size());
    for (size_t i = 0; i < outerDeclaredTypes.size() - refExpr.instTys.size(); ++i) {
        instArgs.emplace_back(outerDeclaredTypes[i]);
    }
    // emplace back `Bool`
    for (auto ty : refExpr.instTys) {
        instArgs.emplace_back(TranslateType(ty));
    }

    if (instArgs.empty()) {
        return &originalFunc;
    }

    // 3. create GetInstantiateValue
    auto resTy = TranslateType(refExpr.GetTy());
    auto loc = TranslateLocation(refExpr);
    return CreateAndAppendExpression<GetInstantiateValue>(loc, resTy, &originalFunc, instArgs, currentBlock)
        ->GetResult();
}

Value* Translator::TranslateFuncRef(const AST::RefExpr& refExpr)
{
    auto target = refExpr.ref.target;
    CJC_ASSERT(target);
    CJC_ASSERT(target->astKind == AST::ASTKind::FUNC_DECL);
    auto loc = TranslateLocation(refExpr);

    if (target->outerDecl != nullptr && target->outerDecl->IsNominalDecl()) {
        // Case 1: member method
        return TranslateMemberFuncRef(refExpr);
    } else {
        // Case 2: global or local function
        auto targetFunc = GetSymbolTable(*target);
        return TranslateGlobalOrLocalFuncRef(refExpr, *targetFunc);
    }
}

Ptr<Value> Translator::Visit(const AST::RefExpr& refExpr)
{
    // Case 1: `this` or `super`
    if (refExpr.isThis || refExpr.isSuper) {
        return TranslateThisOrSuperRef(refExpr);
    }

    // Case 2: variable
    auto target = refExpr.ref.target;
    CJC_ASSERT(target);
    if (target->astKind == AST::ASTKind::VAR_DECL || target->astKind == AST::ASTKind::FUNC_PARAM) {
        return TranslateVarRef(refExpr);
    }

    // Case 3: func
    if (target->astKind == AST::ASTKind::FUNC_DECL) {
        return TranslateFuncRef(refExpr);
    }

    CJC_ABORT();
    return nullptr;
}
