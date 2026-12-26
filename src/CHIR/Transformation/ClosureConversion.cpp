// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/Transformation/ClosureConversion.h"

#include "cangjie/CHIR/IR/Annotation.h"
#include "cangjie/CHIR/Transformation/GenerateVTable/GenerateVTable.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Optimization/FunctionInline.h"
#include "cangjie/CHIR/Optimization/LambdaInline.h"
#include "cangjie/CHIR/IR/Type/PrivateTypeConverter.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"
#include "cangjie/Mangle/CHIRManglingUtils.h"
#include "cangjie/Mangle/CHIRTypeManglingUtils.h"
#include "cangjie/Option/Option.h"
#include "cangjie/Utils/ProfileRecorder.h"

using namespace Cangjie;
using namespace Cangjie::CHIR;

namespace {
const std::string GENERIC_THIS_SRC_NAME = "This";

// Check if the srcFunc is a lambda with signature (JSContext, JSCallInfo) -> JSValue
// Only such lambdas need debug location info for cross-lang debugging
bool IsArkInteropLambdaSignature(const Function& srcFunc)
{
    auto* originalType = srcFunc.GetOriginalLambdaType();
    if (originalType == nullptr) {
        return false;
    }
    auto paramTypes = originalType->GetParamTypes();
    if (paramTypes.size() != 2) {  // 2 params: JSContext, JSCallInfo
        return false;
    }
    auto* retType = originalType->GetReturnType();
    auto getTypeName = [](Type* ty) -> std::string {
        if (ty == nullptr) {
            return "";
        }
        if (auto* refTy = DynamicCast<RefType*>(ty)) {
            ty = refTy->GetRootBaseType();
        }
        if (auto* customTy = DynamicCast<CustomType*>(ty)) {
            return customTy->GetCustomTypeDef()->GetSrcCodeIdentifier();
        }
        return "";
    };
    return getTypeName(paramTypes[0]) == "JSContext" &&
           getTypeName(paramTypes[1]) == "JSCallInfo" &&
           getTypeName(retType) == "JSValue";
}

bool IsCalleeOfApply(const Expression& user, const Value& op)
{
    if (auto apply = DynamicCast<const ApplyBase*>(&user)) {
        return apply->GetCallee() == &op;
    } else if (auto invoke = DynamicCast<const DynamicDispatch*>(&user)) {
        return invoke->GetCallee() == &op;
    }
    return false;
}

bool IsMutableVarType(const Value& value)
{
    if (value.IsParameter()) {
        return false;
    }
    auto ref = DynamicCast<const RefType*>(value.GetType());
    if (ref == nullptr) {
        return false;
    }
    // type is ref, but not ref a class or array, that means this type is a mutable var's type
    return !ref->GetBaseType()->IsReferenceType();
}

void CollectNestedLambdaExpr(
    const Lambda& root, std::vector<Lambda*>& nestedFuncs)
{
    auto preVisit = [&nestedFuncs](Expression& e) {
        if (auto lambdaExpr = DynamicCast<Lambda*>(&e); lambdaExpr) {
            CollectNestedLambdaExpr(*lambdaExpr, nestedFuncs);
            nestedFuncs.emplace_back(lambdaExpr);
            return VisitResult::SKIP;
        }
        return VisitResult::CONTINUE;
    };
    VisitFuncBlocksInTopoSort(*root.GetBody(), preVisit);
}

void GetAllGenericType(Type& type, std::vector<Type*>& result)
{
    if (type.IsGeneric() && std::find(result.begin(), result.end(), &type) == result.end()) {
        result.emplace_back(&type);
    } else {
        for (auto argTy : type.GetTypeArgs()) {
            GetAllGenericType(*argTy, result);
        }
    }
}

void SetAutoEnvImplDefAttr(ClassDef& def)
{
    def.EnableAttr(Attribute::COMPILER_ADD);
    def.EnableAttr(Attribute::NO_REFLECT_INFO);
    def.Set<IsAutoEnvClass>(true);
    def.Set<LinkTypeInfo>(Linkage::INTERNAL);
}

void SetAutoEnvBaseDefAttr(ClassDef& def)
{
    SetAutoEnvImplDefAttr(def);
    def.EnableAttr(Attribute::ABSTRACT);
}

void SetLiftedLambdaAttr(Function& func, Lambda& lambda)
{
    func.EnableAttr(Attribute::COMPILER_ADD);
    func.EnableAttr(Attribute::NO_REFLECT_INFO);
    func.EnableAttr(Attribute::INTERNAL);
    func.Set<LinkTypeInfo>(Linkage::INTERNAL);
    func.SetFuncKind(FuncKind::LAMBDA);
    if (!lambda.GetGenericTypeParams().empty()) {
        func.EnableAttr(Attribute::GENERIC);
    }
    if (lambda.IsCompileTimeValue()) {
        func.EnableAttr(Attribute::CONST);
    }
    if (auto body = lambda.GetBody(); body && body->TestAttr(Attribute::NO_INLINE)) {
        func.EnableAttr(Attribute::NO_INLINE);
    }
}

// After lifting a default-value desugar Lambda to a global Function:
// 1) forward: new Function needs paramDftValHostParam (Lambda's field is not shared);
// 2) reverse: SetParamDftValHostParam also does hostParam.SetParamDftValFunc(liftedDesugar),
//    replacing the old Lambda LocalVar so the host Parameter points at the lifted Function.
// Reuse that Parameter object. AddParam/SetOwnerFunc may already have moved it onto the
// lifted host Function; the link does not depend on which of host and desugar is converted first.
void SetLiftedParamDftValHostParam(Function& liftedDesugar, const Lambda& nestedFunc)
{
    auto hostParam = nestedFunc.GetParamDftValHostParam();
    if (hostParam == nullptr) {
        return;
    }
    liftedDesugar.SetParamDftValHostParam(*hostParam);
}

void SetMemberMethodAttr(Function& func, bool isConst)
{
    func.EnableAttr(Attribute::COMPILER_ADD);
    func.EnableAttr(Attribute::NO_REFLECT_INFO);
    func.EnableAttr(Attribute::INTERNAL);
    func.EnableAttr(Attribute::PUBLIC);
    func.EnableAttr(Attribute::NO_DEBUG_INFO);
    func.Set<LinkTypeInfo>(Linkage::INTERNAL);
    if (isConst) {
        func.EnableAttr(Attribute::CONST);
    }
}

bool FuncTypeHasGenericT(const Function& func)
{
    if (func.GetFuncKind() == FuncKind::LAMBDA) {
        auto funcType = func.GetFuncType();
        auto paramTypes = funcType->GetParamTypes();
        paramTypes.erase(paramTypes.begin());
        for (auto ty : paramTypes) {
            if (ty->IsGenericRelated()) {
                return true;
            }
        }
        return funcType->GetReturnType()->IsGenericRelated();
    } else {
        return func.GetFuncType()->IsGenericRelated();
    }
}

bool IsInCFuncBlockGroup(const BlockGroup& bg)
{
    const BlockGroup* curPos = &bg;
    while (curPos != nullptr && curPos->GetOwnerFunc() == nullptr) {
        auto ownerExpr = curPos->GetOwnerExpression();
        if (ownerExpr == nullptr) {
            return false;
        }
        if (auto lam = DynamicCast<const Lambda*>(ownerExpr); lam && lam->GetFuncType()->IsCFunc()) {
            return true;
        }
        curPos = ownerExpr->GetParentBlockGroup();
    }
    return curPos != nullptr && curPos->GetOwnerFunc()->GetFuncType()->IsCFunc();
}

inline bool IsInCFunc(const LocalVar& localVar)
{
    auto expr = localVar.GetExpr();
    if (auto lam = DynamicCast<const Lambda*>(expr); lam && lam->GetFuncType()->IsCFunc()) {
        return true;
    }
    auto parentBG = expr != nullptr ? expr->GetParentBlockGroup() : nullptr;
    return parentBG != nullptr && IsInCFuncBlockGroup(*parentBG);
}

inline bool IsCFuncOrInCFunc(const Value& srcFunc)
{
    CJC_ASSERT(srcFunc.IsFunc() || srcFunc.IsLocalVar());
    if (srcFunc.IsFunc()) {
        return StaticCast<const Function&>(srcFunc).IsCFunc();
    }
    return IsInCFunc(StaticCast<const LocalVar&>(srcFunc));
}

std::vector<GenericType*> GetVisibleGenericTypesInClosure(const Value& srcFunc)
{
    if (!IsCFuncOrInCFunc(srcFunc)) {
        return GetVisiableGenericTypes(srcFunc);
    }
    auto localVar = DynamicCast<const LocalVar*>(&srcFunc);
    if (localVar == nullptr) {
        return {};
    }
    std::vector<GenericType*> result;
    auto expr = localVar->GetExpr();
    if (auto lam = DynamicCast<const Lambda*>(expr)) {
        const auto& params = lam->GetGenericTypeParams();
        result.insert(result.begin(), params.begin(), params.end());
        if (lam->GetFuncType()->IsCFunc()) {
            return result;
        }
    }
    const BlockGroup* curPos = expr != nullptr ? expr->GetParentBlockGroup() : nullptr;
    while (curPos != nullptr && curPos->GetOwnerFunc() == nullptr) {
        auto ownerExpr = curPos->GetOwnerExpression();
        if (ownerExpr == nullptr) {
            break;
        }
        if (auto lam = DynamicCast<const Lambda*>(ownerExpr)) {
            const auto& params = lam->GetGenericTypeParams();
            result.insert(result.begin(), params.begin(), params.end());
            if (lam->GetFuncType()->IsCFunc()) {
                return result;
            }
        }
        curPos = ownerExpr->GetParentBlockGroup();
    }
    return result;
}

std::vector<Type*> GetOutDefDeclaredTypesInClosure(const LocalVar& srcFunc)
{
    if (!IsInCFunc(srcFunc)) {
        return GetOutDefDeclaredTypes(srcFunc);
    }
    auto visibleGenericTypes = GetVisibleGenericTypesInClosure(srcFunc);
    return std::vector<Type*>(visibleGenericTypes.begin(), visibleGenericTypes.end());
}

bool NeedAddThisType(const Value& srcFunc)
{
    auto localVar = DynamicCast<const LocalVar*>(&srcFunc);
    // only lambda need `This`
    if (localVar == nullptr) {
        return false;
    }
    if (IsInCFunc(*localVar)) {
        return false;
    }
    // only lambda in member method need `This`
    auto outerDecl = localVar->GetTopLevelFunc()->GetOuterDeclaredOrExtendedDef();
    if (outerDecl == nullptr) {
        return false;
    }
    // custom type def must be inheritable, if in extend def, we check extended custom type def
    if (outerDecl->IsEnum() || outerDecl->IsStruct()) {
        return false;
    }
    return outerDecl->CanBeInherited();
}

size_t GetFuncGenericTypeParamNum(const Value& srcFunc)
{
    size_t num = 0;
    if (auto funcBase = DynamicCast<const Function*>(&srcFunc)) {
        num = funcBase->GetGenericTypeParams().size();
    } else {
        auto lambda = StaticCast<Lambda*>(StaticCast<const LocalVar&>(srcFunc).GetExpr());
        num = lambda->GetGenericTypeParams().size();
    }
    return num;
}

/** `givInstTypes` store all instantiated info, we need to know what CustomTypeDef's generic params are instantiated.
 *  extend def is different with other CustomTypeDefs, let's view some cases
 *  case 1:
 *  class A<X, Y, Z> {}
 *  extend<T1, T2, T3> A<T2, T1, Option<T3>> {}
 *  if there is a type `A<Bool, Int32, Option<Unit>>`, we need to know T1 is Int32, T2 is Bool, T3 is Unit
 *  so return value is expected to be vector{Int32, Bool, Unit}
 *
 *  case 2:
 *  extend CPointer<Bool> {}
 *  there isn't generic type param in extend def, so if we meet type `CPointer<Bool>`,
 *  so return value is expected to be an empty vector
 *
 *  case 3:
 *  if extended type in extend def is not matched with input type, core dump will come
 *  that means if extend def is `extend CPointer<Bool> {}`, its extended type is `CPointer<Bool>`,
 *  but we set `CPointer<Int32>` as input(`givInstTypes` is {Int32, ...}), ir must be wrong
 */
std::vector<Type*> GetInstTypeParamsForCustomTypeDef(const std::vector<Type*>& givInstTypes, const Value& srcFunc)
{
    if (IsCFuncOrInCFunc(srcFunc)) {
        return std::vector<Type*>{};
    }
    auto memberFunc = DynamicCast<const Function*>(&srcFunc);
    if (memberFunc == nullptr) {
        memberFunc = GetTopLevelFunc(srcFunc);
    }
    CJC_NULLPTR_CHECK(memberFunc);
    auto parentCustomTypeDef = memberFunc->GetParentCustomTypeDef();
    // only member function need to modify instantiated types
    if (parentCustomTypeDef == nullptr) {
        return std::vector<Type*>{};
    }
    if (auto extendDef = DynamicCast<ExtendDef*>(parentCustomTypeDef)) {
        auto extendedType = extendDef->GetExtendedType();
        auto genericTypeArgs = extendedType->GetTypeArgs();
        auto instTypeArgs =
            std::vector<Type*>(givInstTypes.begin(), givInstTypes.begin() + static_cast<long>(genericTypeArgs.size()));
        std::unordered_map<const GenericType*, Type*> genericMap;
        CJC_ASSERT(genericTypeArgs.size() == instTypeArgs.size());
        for (size_t i = 0; i < genericTypeArgs.size(); ++i) {
            auto newMap = genericTypeArgs[i]->CalculateGenericTyMapping(*instTypeArgs[i]);
            CJC_ASSERT(newMap.first);
            genericMap.merge(newMap.second);
        }
        std::vector<Type*> result;
        for (auto ty : extendDef->GetGenericTypeParams()) {
            result.emplace_back(genericMap.at(ty));
        }
        return result;
    } else {
        size_t offset = parentCustomTypeDef->GetGenericTypeParams().size();
        return std::vector<Type*>(givInstTypes.begin(), givInstTypes.begin() + static_cast<long>(offset));
    }
}

void RemoveGetInstantiateValue(std::vector<Expression*>& maybeGetInsValue)
{
    for (auto expr : maybeGetInsValue) {
        auto getInsValue = DynamicCast<GetInstantiateValue*>(expr);
        if (getInsValue == nullptr) {
            continue;
        }
        auto op = getInsValue->GetGenericResult();
        for (auto user : getInsValue->GetResult()->GetUsers()) {
            user->ReplaceOperand(getInsValue->GetResult(), op);
        }
        expr->RemoveSelfFromBlock();
    }
}

FuncType* GetFuncTypeWithoutThisPtrFromAutoEnvType(ClassType& autoEnvType, CHIRBuilder& builder)
{
    CJC_ASSERT(autoEnvType.IsAutoEnv());
    if (autoEnvType.IsAutoEnvBase()) {
        auto [paramTypes, retType] = GetFuncTypeWithoutThisPtrFromAutoEnvBaseType(autoEnvType);
        auto funcTy = builder.GetType<FuncType>(paramTypes, retType);
        return StaticCast<FuncType*>(builder.WithModal(funcTy, autoEnvType.GetModalInfo()));
    } else {
        auto superTy = autoEnvType.GetSuperClassTy(&builder);
        CJC_NULLPTR_CHECK(superTy);
        superTy = StaticCast<ClassType*>(builder.WithModal(superTy, autoEnvType.GetModalInfo()));
        return GetFuncTypeWithoutThisPtrFromAutoEnvType(*superTy, builder);
    }
}

void PrintMutableVarInfo(const CHIR::Position& pos)
{
    auto posMsg = " in the line:" + std::to_string(pos.line) + " and the column:" + std::to_string(pos.column);
    auto msg = "The mut var" + posMsg + " was boxed";
    std::cout << msg << std::endl;
}

void PrintNestedFuncInfo(const CHIR::Position& pos)
{
    auto posMsg = " in the line:" + std::to_string(pos.line) + " and the column:" + std::to_string(pos.column);
    auto msg = "The nested func" + posMsg + " was closure converted";
    std::cout << msg << std::endl;
}

ClassType* InstantiateAutoEnvBaseType(ClassDef& autoEnvBaseDef, const FuncType& funcType, CHIRBuilder& builder)
{
    std::vector<Type*> typeArgs;
    if (autoEnvBaseDef.TestAttr(Attribute::GENERIC)) {
        for (auto ty : funcType.GetTypeArgs()) {
            typeArgs.emplace_back(ty->GetDataType(builder));
        }
    }
    return builder.GetType<ClassType>(&autoEnvBaseDef, typeArgs);
}

void LiftCustomDefType(CustomTypeDef& def, TypeConverterForCC& converter)
{
    auto preVisit = [&converter](Expression& e) {
        converter.VisitExpr(e);
        return VisitResult::CONTINUE;
    };
    for (auto method : def.GetMethods()) {
        Visitor::Visit(*method, preVisit);
        converter.VisitValue(*method);
    }
    converter.VisitDef(def);
}

void CreateVirtualFuncInAutoEnvBaseDef(ClassDef& autoEnvBaseDef,
    const std::string& funcName, const std::vector<Type*>& paramsAndRetType, CHIRBuilder& builder)
{
    std::vector<Type*> paramTypes{builder.GetType<RefType>(autoEnvBaseDef.GetType())};
    CJC_ASSERT(!paramsAndRetType.empty());
    for (size_t i = 0; i < paramsAndRetType.size() - 1; ++i) {
        paramTypes.emplace_back(paramsAndRetType[i]);
    }
    auto methodTy = builder.GetType<FuncType>(paramTypes, paramsAndRetType.back());
    std::string mangleName;
    if (funcName == GENERIC_VIRTUAL_FUNC) {
        mangleName = CHIRMangling::ClosureConversion::GenerateGenericAbstractFuncMangleName(autoEnvBaseDef);
    } else if (funcName == INST_VIRTUAL_FUNC) {
        mangleName = CHIRMangling::ClosureConversion::GenerateInstantiatedAbstractFuncMangleName(autoEnvBaseDef);
    }
    auto abstractMethod = builder.CreateFunction(methodTy, mangleName, funcName, "", autoEnvBaseDef.GetPackageName());
    abstractMethod->EnableAttr(Attribute::ABSTRACT);
    abstractMethod->EnableAttr(Attribute::PUBLIC);
    abstractMethod->EnableAttr(Attribute::NO_DEBUG_INFO);

    for (size_t i = 0; i < paramsAndRetType.size() - 1; ++i) {
        builder.CreateParameter(paramTypes[i], INVALID_LOCATION, *abstractMethod);
    }

    autoEnvBaseDef.AddMethod(abstractMethod);
}

FuncType* GetMethodTypeInAutoEnvGenericDef(const ClassDef& def)
{
    if (def.GetType()->IsAutoEnvGenericBase()) {
        auto methods = def.GetMethods();
        CJC_ASSERT(methods.size() == 1);
        return methods[0]->GetFuncType();
    }
    auto superDef = def.GetSuperClassDef();
    CJC_NULLPTR_CHECK(superDef);
    return GetMethodTypeInAutoEnvGenericDef(*superDef);
}

std::pair<std::vector<Type*>, Type*> CreateFuncTypeWithBoxType(
    const ClassDef& curDef, const std::vector<Type*>& instFuncTypeArgs,
    const std::unordered_map<const GenericType*, Type*>& replaceTable, CHIRBuilder& builder)
{
    auto parentFuncType = GetMethodTypeInAutoEnvGenericDef(curDef);
    auto genericParamTypes = parentFuncType->GetParamTypes();
    std::vector<Type*> paramTypes;
    CJC_ASSERT(!genericParamTypes.empty());
    genericParamTypes.erase(genericParamTypes.begin());
    CJC_ASSERT(!instFuncTypeArgs.empty());
    // `parentFuncType` should be (Class-AutoEnv&, T1, T2, ... Tn) -> Tn+1
    // so `genericParamTypes` should be (T1, T2, ... Tn)
    // `instFuncTypeArgs` should be (T1, T2, ... Tn, Tn+1), `Tn+1` is return type
    // so genericParamTypes.size() == instFuncTypeArgs.size() - 1
    CJC_ASSERT(genericParamTypes.size() == instFuncTypeArgs.size() - 1);
    for (size_t i = 0; i < instFuncTypeArgs.size() - 1; ++i) {
        auto paramTy = ReplaceRawGenericArgType(*instFuncTypeArgs[i], replaceTable, builder);
        if (!VirMethodParamTypeIsMatched(*genericParamTypes[i], *paramTy)) {
            paramTypes.emplace_back(CreateBoxRefTypeIfNeed(*paramTy, builder));
        } else {
            paramTypes.emplace_back(paramTy);
        }
    }
    Type* retType = ReplaceRawGenericArgType(*instFuncTypeArgs.back(), replaceTable, builder);
    if (!VirMethodReturnTypeIsMatched(*retType, *parentFuncType->GetReturnType())) {
        retType = CreateBoxRefTypeIfNeed(*retType, builder);
    }
    return {paramTypes, retType};
}

std::string GenerateSrcCodeIdentifier(Value& memberVar)
{
    auto memberName = memberVar.GetSrcCodeIdentifier();
    if (memberName.empty()) {
        // let x = 1; let y = { => x }; if compile with `-g`, like `cjc -g xxx.cj`
        // CHIR is:
        // %0: Int64& = Allocate(Int64)
        // %1: Unit = Debug(%0, x)
        // %2: Unit = Store(1, %0)
        // %3: Int64 = Load(%0) --> %3 is captured by lambda expr
        if (auto envLocalVar = DynamicCast<LocalVar*>(&memberVar)) {
            if (auto loadEnvVar = DynamicCast<Load*>(envLocalVar->GetExpr())) {
                memberName = loadEnvVar->GetLocation()->GetSrcCodeIdentifier();
            }
        }
    }
    if (memberName.empty()) {
        memberName = memberVar.GetIdentifier();
    }
    return memberName;
}

void ReplaceEnvVarWithMemberVar(const std::vector<Value*>& capturedValues,
    Expression* firstExpr, Function& globalFunc, Value& curCalss, CHIRBuilder& builder)
{
    uint64_t capturedValueIndex = 0;
    Expression* lastExpr = firstExpr;
    auto parentBlock = firstExpr ? firstExpr->GetParentBlock() : globalFunc.GetEntryBlock();
    for (auto capturedVal : capturedValues) {
        auto envTy = IsMutableVarType(*capturedVal) ? capturedVal->GetType()
                                                    : builder.GetType<RefType>(capturedVal->GetType());
        Expression* field = builder.CreateExpression<GetElementRef>(
            envTy, &curCalss, std::vector<uint64_t>{capturedValueIndex}, parentBlock);
        if (lastExpr == nullptr) {
            globalFunc.GetEntryBlock()->InsertExprIntoHead(*field);
        } else {
            field->MoveAfter(lastExpr);
        }
        lastExpr = field;
        field = builder.CreateExpression<Load>(capturedVal->GetType(), field->GetResult(), parentBlock);
        field->MoveAfter(lastExpr);
        lastExpr = field;
        for (auto user : capturedVal->GetUsers()) {
            if (user->GetTopLevelFunc() != &globalFunc) {
                continue;
            }
            user->ReplaceOperand(capturedVal, field->GetResult());
        }
        CJC_ASSERT(!field->GetResult()->GetUsers().empty());
        ++capturedValueIndex;
    }
}

void ReplaceThisTypeInApplyAndInvoke(
    Lambda& nestedFunc, const std::vector<GenericType*>& genericTypeParams, CHIRBuilder& builder)
{
    if (!NeedAddThisType(*nestedFunc.GetResult())) {
        return;
    }
    CJC_ASSERT(!genericTypeParams.empty());
    auto ThisType = genericTypeParams[0];
    ConvertTypeFunc convertFunc = [&ThisType, &builder](Type& type) {
        // convert `This&` and `This` to generic type which declared in current scope
        return ReplaceThisTypeToConcreteType(type, *ThisType, builder);
    };
    PrivateTypeConverter converter(convertFunc, builder);
    auto preVisit = [&converter](Expression& e) {
        converter.VisitExpr(e);
        return VisitResult::CONTINUE;
    };
    Visitor::Visit(*nestedFunc.GetBody(), preVisit);
}

std::vector<GenericType*> CreateGenericTypeParamForAutoEnvImplDef(const Value& srcFunc, CHIRBuilder& builder)
{
    auto visiableGenericTypes = GetVisibleGenericTypesInClosure(srcFunc);
    if (NeedAddThisType(srcFunc)) {
        visiableGenericTypes.insert(
            visiableGenericTypes.begin(), builder.GetType<GenericType>("This", GENERIC_THIS_SRC_NAME));
    }
    return visiableGenericTypes;
}

Value* CastTypeFromAutoEnvRefToFuncType(FuncType& srcFuncType, Value& autoEnvObj,
    Expression& user, const std::vector<Type*>& genericTypeParams, CHIRBuilder& builder)
{
    /**
     * when a class inherit an instantiated class, this child class does not rewrite parent's one function
     * Interface A<T> {
     *     func foo(a: T) {}
     * }
     * class B <: A<Bool> {
     * }
     * In B, we will generate a func B::foo with type (Box<Bool>&) -> Unit to meet consistent function signatures in vtable
     * However when we got a function call B::foo(true), we should get its real function type (Bool) -> Unit,
     *   and type info is stored in orphan flag in generic type.
     */
    Type* unboxRetTy = RemoveBoxTypeShellIfNeed(srcFuncType);
    if (auto giv = DynamicCast<GetInstantiateValue*>(&user)) {
        auto allInstTypes = giv->GetInstantiateTypes();
        std::unordered_map<const GenericType*, Type*> replaceMap;
        CJC_ASSERT(allInstTypes.size() >= genericTypeParams.size());
        size_t offset = allInstTypes.size() - genericTypeParams.size();
        for (size_t i = offset, j = 0; i < allInstTypes.size(); ++i, ++j) {
            if (auto gTy = DynamicCast<GenericType*>(genericTypeParams[j])) {
                replaceMap.emplace(gTy, allInstTypes[i]);
            }
        }
        /*
            maybe lambda's return type carry with generic type declared in lambda, these generic types must be
            replaced to types declared in current scope
            func foo() {
                func goo<T>(a: T) {a}
                return goo<Int32>
            }
            lambda goo's return type is `T`, we can't generate UnBoxToValue like:
            UnBoxToValue(Class-$Auto_Env_xxx&, (T)->T),
            actually UnBoxToValue(Class-$Auto_Env_xxx&, (Int32)->Int32) is correct
        */
        unboxRetTy = ReplaceRawGenericArgType(*unboxRetTy, replaceMap, builder);
    } else {
        /*  we need to get instantiated func type, it must be from $Auto_Env_Base_xxx, but not
            operand of user
            the type of operand may contain generic type which not declared in current scope. e.g.
            func foo<T1>(x: T1) {
                func goo(y: T1): T1 {
                    var a = goo
                    a(y) // there is a `%0 = Load(a)`, and then is `Apply(%0, y)`
                         // type of `a` is `(T1)->T1`, T1 can't be recognized after `func goo` being lifted
                         // to member function, so `T1` must be converted to new generic type which declared in
                         // $Auto_Env_Base_xxx
                }
                goo(x)
            }
        */
        auto autoEnvObjTy = StaticCast<ClassType*>(StaticCast<RefType*>(autoEnvObj.GetType())->GetBaseType());
        unboxRetTy = GetFuncTypeWithoutThisPtrFromAutoEnvType(*autoEnvObjTy, builder);
    }
    // typecast from Class-$Auto_Env_xxx& to func type
    auto castExpr = builder.CreateExpression<UnBoxToValue>(unboxRetTy, &autoEnvObj, user.GetParentBlock());
    castExpr->MoveBefore(&user);
    return castExpr->GetResult();
}

void PrintGlobalFuncInfo(const CHIR::Position& pos)
{
    std::string posMsg = " in the line:" + std::to_string(pos.line) + " and the column:" + std::to_string(pos.column);
    auto msg = "The top level func" + posMsg + " was closure converted";
    std::cout << msg << std::endl;
}

bool ApplyNeedConvertToInvoke(const ApplyBase& apply)
{
    /*
        if callee is local var or parameter, not a function, we need to replace Apply expr with Invoke expr
        func foo(a: ()->Unit) {
            a() // callee `a` is paramter, `Apply(a)` need be converted to `Invoke(a)`
                // note: except for CFunc type
        }
    */
    return !apply.GetCallee()->IsFunc() && apply.GetCallee()->GetType()->IsCJFunc();
}

bool TypeCastNeedConvertToBox(Expression& e)
{
    if (e.GetExprKind() != CHIR::ExprKind::CLASS_STATIC_CAST) {
        return false;
    }
    // TypeCast(value type, func type) need to be converted to Box(value type, Class-$Auto_Env_xxx&)
    // ps: value type is non-func type, func type is not CFunc type
    auto typecast = StaticCast<TypeCast*>(&e);
    return typecast->GetTargetType()->IsCJFunc() && !typecast->GetSourceType()->IsCJFunc();
}

bool TypeCastNeedConvertToUnBox(Expression& e)
{
    if (e.GetExprKind() != CHIR::ExprKind::CLASS_STATIC_CAST) {
        return false;
    }
    // TypeCast(func type, value type) need to be converted to UnBoxToValue(Class-$Auto_Env_xxx&, value type)
    // ps: value type is non-func type, func type is not CFunc type
    auto typecast = StaticCast<TypeCast*>(&e);
    return typecast->GetSourceType()->IsCJFunc() && !typecast->GetTargetType()->IsCJFunc();
}

bool BoxNeedConvertToTypeCast(Expression& e)
{
    if (e.GetExprKind() != CHIR::ExprKind::BOX) {
        return false;
    }
    // Box(func type, ref type) need to be converted to TypeCast(Class-$Auto_Env_xxx&, ref type)
    // ps: func type is not CFunc type
    auto box = StaticCast<Box*>(&e);
    return box->GetSourceType()->IsCJFunc();
}

bool UnBoxNeedConvertToTypeCast(Expression& e)
{
    if (e.GetExprKind() != CHIR::ExprKind::UNBOX_TO_VALUE) {
        return false;
    }
    // UnBoxToValue(ref type, func type) need to be converted to TypeCast(ref type, Class-$Auto_Env_xxx&)
    // ps: func type is not CFunc type
    auto box = StaticCast<UnBoxToValue*>(&e);
    return box->GetTargetType()->IsCJFunc();
}

std::vector<size_t> OperandNeedTypeCast(
    const std::vector<Value*>& args, const std::vector<Type*>& paramTypes, size_t offset)
{
    std::vector<size_t> index;
    CJC_ASSERT(args.size() == paramTypes.size());
    for (size_t i = 0; i < paramTypes.size(); ++i) {
        auto paramTy = paramTypes[i]->StripAllRefs();
        auto argTy = args[i]->GetType()->StripAllRefs();
        if (!paramTy->IsAutoEnvBase() || !argTy->IsAutoEnvBase()) {
            continue;
        }
        auto paramTyDef = StaticCast<ClassType*>(paramTy)->GetClassDef();
        auto argTyDef = StaticCast<ClassType*>(argTy)->GetClassDef();
        // only typecast when argTy is Auto_Env_instBase and paramTy is Auto_Env_genericBase
        if (argTyDef->GetSuperClassDef() == paramTyDef) {
            index.emplace_back(i + offset);
        }
    }

    return index;
}

Type* GetFieldBaseType(const Value& base)
{
    if (!base.IsLocalVar()) {
        return base.GetType();
    }
    auto expr = StaticCast<const LocalVar&>(base).GetExpr();
    if (expr->GetExprKind() != CHIR::ExprKind::CLASS_STATIC_CAST) {
        return base.GetType();
    }
    // there may be a typecast from enum type to tuple type:
    // %1: Enum-Option<xxx> = xxx
    // %2: Tuple<Bool, xxx> = TypeCast(%1, Tuple<Bool, xxx>)
    // this typecast is for codegen, expect to be removed later
    auto srcValType = StaticCast<TypeCast*>(expr)->GetSourceValue()->GetType();
    if (srcValType->IsEnum()) {
        return nullptr;
    } else {
        return base.GetType();
    }
}

bool FieldRetValNeedWrapper(const Field& e, CHIRBuilder& builder)
{
    auto fieldRetType = e.GetResult()->GetType()->StripAllRefs();
    // only Auto_Env_InstBase need wrapper
    if (!fieldRetType->IsAutoEnvInstBase()) {
        return false;
    }

    Type* declaredType = GetFieldBaseType(*e.GetBase());
    if (declaredType == nullptr) {
        return true;
    }
    // same reason with `GetElementRef`
    for (auto& idx : e.GetPath()) {
        declaredType = GetFieldOfType(*declaredType, idx, builder);
        CJC_NULLPTR_CHECK(declaredType);
    }
    declaredType = declaredType->StripAllRefs();
    return !declaredType->IsAutoEnvInstBase();
}

bool IsAutoEnvGenericType(const Type& type)
{
    if (!type.IsAutoEnv()) {
        return false;
    }
    if (type.IsAutoEnvGenericBase()) {
        return true;
    }
    /**
     *  if `type` is sub type of Auto_Env_GenericBase, and `type` is not Auto_Env_InstBase,
     *  it must only have one method with suffix `$g`, such as:
     *  func foo<T>(a: T): Unit {
     *      println("foo")
     *  }
     *  func goo(a: Int32): Unit {
     *      println("goo")
     *  }
     *  var x = goo
     *  x = foo<Int32>  // there is a TypeCast, from `AutoEnvFoo` to `AutoEnvInstBase`
     *  the `AutoEnvFoo` is like the following class:
     *  class AutoEnvFoo<T> <: AutoEnvGenericBase<T, Unit> {
     *      public func foo_$g(a: T): Unit {
     *          return foo(a)
     *      }
     *  }
     *  only have one method with suffix `$g`, so we need to use AutoEnvWrapper to wrap the `AutoEnvFoo`
     */
    auto parentType = StaticCast<const ClassType&>(type).GetClassDef()->GetSuperClassTy();
    return parentType && parentType->IsAutoEnvGenericBase() && !type.IsAutoEnvInstBase();
}

std::pair<bool, std::vector<size_t>> EnumConstructorNeedTypeCast(const Expression& e)
{
    std::vector<size_t> index;
    if (e.GetExprKind() != CHIR::ExprKind::TUPLE) {
        return {false, index};
    }
    const auto& tuple = StaticCast<const Tuple&>(e);
    auto resultType = tuple.GetResult()->GetType();
    if (!resultType->IsEnum()) {
        return {false, index};
    }
    auto enumDef = StaticCast<EnumType*>(resultType)->GetEnumDef();
    auto idxExpr = StaticCast<Constant*>(StaticCast<LocalVar*>(tuple.GetOperand(0))->GetExpr());
    size_t idx = 0;
    if (idxExpr->IsIntLit()) {
        idx = idxExpr->GetUnsignedIntLitVal();
    } else if (idxExpr->IsBoolLit()) {
        idx = idxExpr->GetBoolLitVal() ? 1 : 0;
    } else {
        CJC_ABORT();
    }
    /** enum E<T> {
     *      A(()->T)
     *  }
     *  %0: E<Bool> = Tuple(0, ()->Bool)
     *  param type of E.A is `()->T`, but Tuple arg's type is `()->Bool`, a TypeCast is needed
     *  closure type of `()->T` is Class-$AutoEnvGenericBase, closure type of `()->Bool` is Class-$AutoEnvInstBase
     *  Class-$AutoEnvGenericBase is parent type of Class-$AutoEnvInstBase
     *  we can cast type from sub type to parent type
     */
    auto constructor = enumDef->GetCtor(idx);
    auto paramTypes = constructor.funcType->GetParamTypes();
    auto args = tuple.GetElementValues();
    args.erase(args.begin());
    index = OperandNeedTypeCast(args, paramTypes, 1);
    return {!index.empty(), index};
}

std::pair<bool, std::vector<size_t>> TupleNeedTypeCast(const Expression& e)
{
    std::vector<size_t> index;
    if (e.GetExprKind() != CHIR::ExprKind::TUPLE) {
        return {false, index};
    }
    const auto& tuple = StaticCast<const Tuple&>(e);
    auto resultType = tuple.GetResult()->GetType();
    if (!resultType->IsTuple()) {
        return {false, index};
    }
    /** func foo<T>(a:(Bool, ()->T)) {}
     *  func goo(): Bool { true }
     *  foo<Bool>((true, goo))
     *
     *  closure type of `()->T` is Class-$AutoEnvGenericBase, closure type of `()->Bool` is Class-$AutoEnvInstBase
     *  Class-$AutoEnvGenericBase is parent type of Class-$AutoEnvInstBase
     *  we can cast type from sub type to parent type
     */
    auto expectedTypes = StaticCast<TupleType*>(resultType)->GetElementTypes();
    auto args = tuple.GetElementValues();
    index = OperandNeedTypeCast(args, expectedTypes, 0);
    return {!index.empty(), index};
}

void AddTypeCastForOperand(const std::pair<Expression*, std::vector<size_t>>& e, CHIRBuilder& builder)
{
    auto expr = e.first;
    auto parentBlock = expr->GetParentBlock();
    for (auto idx : e.second) {
        auto op = expr->GetOperand(idx);
        auto sourceType = StaticCast<ClassType*>(op->GetType()->StripAllRefs());
        // Upcasting a closure changes its class, not its allocation region.
        auto superType = builder.WithModal(sourceType->GetClassDef()->GetSuperClassTy(), sourceType->GetModalInfo());
        auto expectedType = builder.GetType<RefType>(superType);
        auto typecast = builder.CreateExpression<ClassStaticCast>(expectedType, op, parentBlock);
        typecast->MoveBefore(expr);
        expr->ReplaceOperand(idx, typecast->GetResult());
    }
}

void ReplaceOperandWithAutoEnvWrapperClass(
    Value& op, Value& autoEnvWrapperClass, const std::unordered_set<Expression*>& skip)
{
    for (auto user : op.GetUsers()) {
        if (skip.find(user) != skip.end() || user->GetExprKind() == CHIR::ExprKind::INSTANCEOF) {
            continue;
        }
        user->ReplaceOperand(&op, &autoEnvWrapperClass);
    }
}

/// Propagate the wrapped AutoEnv's modal onto the `$Cw` ClassType (and a RefType of it).
/// ClassDef stays modal-free; modal lives only on the ClassType instance used by Allocate.
std::pair<ClassType*, RefType*> GetModalAwareAutoEnvWrapperTypes(
    CHIRBuilder& builder, ClassDef& wrapperDef, const Type& srcAutoEnvType)
{
    auto modal = srcAutoEnvType.StripAllRefs()->GetModalInfo();
    auto wrapperTy = StaticCast<ClassType*>(builder.WithModal(wrapperDef.GetType(), modal));
    return {wrapperTy, builder.GetType<RefType>(wrapperTy)};
}

ClassType* GetAutoEnvGenericBase(ClassType& closureType, CHIRBuilder& builder)
{
    if (closureType.IsAutoEnvGenericBase()) {
        return &closureType;
    }
    auto superType = closureType.GetSuperClassTy(&builder);
    return GetAutoEnvGenericBase(*superType, builder);
}

ClassType* InstantiateAutoEnvGenericBaseType(ClassType& closureType, const Expression& e, CHIRBuilder& builder)
{
    /** there are some scenario we need to discuss:
     *  1. lambda recursively call itself directly
     *  func foo(): Unit {
     *      func goo<T>(a: T): Unit {
     *          goo<Int64>(1)
     *          goo<Bool>(true)
     *      }
     *  }
     *  after closure conversion:
     *  abstract class AutoEnvGenericBase<T1, T2> {
     *      open public func $GenericVirtualFunc(p: T1): T2
     *  }
     *  class AutoEnvGoo<T> <: AutoEnvGenericBase<T, Unit> {
     *      override public func goo_&g(a: T): Unit {
     *          goo<T>(this, a)
     *      }
     *  }
     *  func goo<T>(env: AutoEnvGoo<T>&, a: T): Unit {
     *      ...
     *      %1: Unit = Apply(AutoEnvGoo<Int64>& -> goo_&g, env, a) // goo<Int64>(1)
     *      %2: Unit = Apply(AutoEnvGoo<Bool>& -> goo_&g, env, a)  // goo<Bool>(true)
     *  }
     *  env's type is always `AutoEnvGoo<T>&`, but in different `Apply`, ThisType should be different,
     *  otherwise, we will lost instantiated type info and some APIs might get wrong result
     *
     *  2. lambda recursively call itself indirectly
     *  func foo(): Unit {
     *      func goo<T>(a: T): Unit {
     *          func hoo() {
     *              goo<Int64>(1)
     *              goo<Bool>(true)
     *          }
     *      }
     *  }
     *  after closure conversion:
     *  abstract class AutoEnvGenericBase1<T1> {
     *      open public func $GenericVirtualFunc(): T1
     *  }
     *  abstract class AutoEnvGenericBase2<T1, T2> {
     *      open public func $GenericVirtualFunc(p: T1): T2
     *  }
     *  class AutoEnvGoo<T> <: AutoEnvGenericBase2<T, Unit> {
     *      override public func $GenericVirtualFunc(a: T): Unit {
     *          goo<T>(this, a)
     *      }
     *  }
     *  abstract class AutoEnvInstBase <: AutoEnvGenericBase1<Unit> {
     *      open public func $InstVirtualFunc(): Unit
     *  }
     *  class AutoEnvHoo<T> <: AutoEnvInstBase {
     *      var v1: AutoEnvGenericBase<T, Unit>&
     *      override public func $GenericVirtualFunc(): Box<Unit>& {
     *          hoo<T>(this)
     *      }
     *      override public func $InstVirtualFunc(): Unit {
     *          hoo<T>(this)
     *      }
     *  }
     *  func hoo<T>(env: AutoEnvHoo<T>&): Unit {
     *      ...
     *      %1: AutoEnvGenericBase<T, Unit>& = env.v1
     *      %2: Int64 = Constant(1)
     *      %3: Unit = Invoke(AutoEnvGenericBase<Int64, Unit>& -> $GenericVirtualFunc, %1, %2) // goo<Int64>(1)
     *      %4: Bool = Constant(true)
     *      %5: Unit = Invoke(AutoEnvGenericBase<Bool, Unit>& -> $GenericVirtualFunc, %1, %4)  // goo<Bool>(true)
     *  }
     *  the same reason with scenario 1
     */
    if (!closureType.IsGenericRelated()) {
        return &closureType;
    }
    std::vector<Type*> funcTypeArgs;
    if (auto apply = Cangjie::DynamicCast<const ApplyBase*>(&e)) {
        for (auto arg : apply->GetArgs()) {
            funcTypeArgs.emplace_back(arg->GetType());
        }
    } else {
        return &closureType;
    }
    funcTypeArgs.emplace_back(e.GetResultType());
    auto autoEnvGenericBase = GetAutoEnvGenericBase(closureType, builder);
    auto autoEnvTypeArgs = autoEnvGenericBase->GetGenericArgs();
    std::unordered_map<const GenericType*, Type*> replaceTable;
    CJC_ASSERT(autoEnvTypeArgs.size() == funcTypeArgs.size());
    for (size_t i = 0; i < funcTypeArgs.size(); ++i) {
        auto mapping = autoEnvTypeArgs[i]->CalculateGenericTyMapping(*funcTypeArgs[i]);
        if (mapping.first) {
            replaceTable.merge(mapping.second);
        }
    }
    return StaticCast<ClassType*>(ReplaceRawGenericArgType(closureType, replaceTable, builder));
}

std::vector<Type*> GetInstFuncTypeArgsOfAutoEnvWrapper(ClassDef& autoEnvWrapperDef, CHIRBuilder& builder)
{
    auto autoEnvGenericBaseType = autoEnvWrapperDef.GetSuperClassTy()->GetSuperClassTy(&builder);
    std::unordered_map<const GenericType*, Type*> instMap;
    autoEnvGenericBaseType->GetInstMap(instMap, builder);
    auto genericFuncType = autoEnvGenericBaseType->GetClassDef()->GetMethods().front()->GetFuncType();
    auto instFuncType = ReplaceRawGenericArgType(*genericFuncType, instMap, builder);
    auto instFuncTypeArgs = instFuncType->GetTypeArgs();
    instFuncTypeArgs.erase(instFuncTypeArgs.begin());
    return instFuncTypeArgs;
}
} // namespace

ClosureConversion::ClosureConversion(Package& package, CHIRBuilder& builder, const GlobalOptions& opts,
    const std::unordered_set<Function*>& srcCodeImportedFuncs)
    : package(package),
      builder(builder),
      objClass(*builder.GetObjectTy()->GetClassDef()),
      opts(opts),
      srcCodeImportedFuncs(srcCodeImportedFuncs)
{
}

std::set<std::string> ClosureConversion::GetCCOutFuncsRawMangle() const
{
    return ccOutFuncsRawMangle;
}

std::unordered_set<ClassDef*> ClosureConversion::GetUselessClassDef() const
{
    return uselessClasses;
}

std::unordered_set<Function*> ClosureConversion::GetUselessLambda() const
{
    return uselessLambda;
}

std::vector<Lambda*> ClosureConversion::CollectNestedFunctions()
{
    Utils::ProfileRecorder recorder("ClosureConversion", "CollectNestedFunctions");
    std::vector<Lambda*> nestedFuncs;
    Function* curOutFunc = nullptr;
    auto preVisit = [&nestedFuncs, &curOutFunc, this](Expression& e) {
        if (auto lambdaExpr = DynamicCast<Lambda*>(&e); lambdaExpr) {
            // we must collect inner lambda first, and then outer lambda,
            // because we need to lift lambda from inner to outer
            CollectNestedLambdaExpr(*lambdaExpr, nestedFuncs);
            nestedFuncs.emplace_back(lambdaExpr);
            if (opts.enIncrementalCompilation) {
                if (!curOutFunc->GetRawMangledName().empty()) {
                    ccOutFuncsRawMangle.emplace(curOutFunc->GetRawMangledName());
                }
            }
            return VisitResult::SKIP;
        }
        return VisitResult::CONTINUE;
    };
    for (auto func : package.GetGlobalFuncsWithBody()) {
        if (func->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        curOutFunc = func;
        VisitFuncBlocksInTopoSort(*func->GetBody(), preVisit);
    }
    return nestedFuncs;
}

std::string ClosureConversion::GenerateGlobalFuncIdentifier(const Lambda& lambda)
{
    auto it = duplicateLambdaName.find(lambda.GetIdentifier());
    CJC_ASSERT(it != duplicateLambdaName.end());
    if (it->second == 0) {
        return lambda.GetIdentifier();
    } else {
        return lambda.GetIdentifier() + "$" + std::to_string(it->second);
    }
}

Ptr<LocalVar> ClosureConversion::CreateAutoEnvImplObject(
    Block& parent, ClassType& autoEnvImplType, const std::vector<Value*>& envs, Expression& user, Value& srcFunc)
{
    auto instantiateClassTy = GenerateInstantiatedClassType(autoEnvImplType, user, srcFunc);
    // Propagate source FuncType modal (e.g. `@local? func h()`) onto the concrete AutoEnv
    // ClassType so Allocate lowers to cj_malloc_local_object instead of heap malloc.
    // ClassDef names stay modal-free; modal lives only on the ClassType instance.
    auto srcModal = srcFunc.GetType()->StripAllRefs()->GetModalInfo();
    instantiateClassTy = StaticCast<ClassType*>(builder.WithModal(instantiateClassTy, srcModal));
    auto refType = builder.GetType<RefType>(instantiateClassTy);
    Expression* expr = builder.CreateExpression<Allocate>(refType, instantiateClassTy, &parent);
    auto obj = expr->GetResult();
    // Place Allocate as early as possible for recursive-lambda / default-arg visibility.
    // Keep the allocation in its original block so loops create distinct environments.
    // Preserve the active region at the use, including an exclave's EndRegion.
    // Example that needs early placement:
    //   func foo1() {
    //       func foo2(a!: Int32 = 1) { foo2(); return 1}
    //       foo2()
    //   }
    auto placeAllocate = [&parent, &user](Expression& alloc) {
        Expression* boundary = nullptr;
        // Scan from the block's beginning up to (but not including) user, keeping
        // the last StartRegion/EndRegion before the lambda's use. Allocate after
        // that boundary to match user's active region: inside the region opened by
        // StartRegion, or outside the one closed by EndRegion (possibly in an outer
        // region). With no preceding boundary, block entry has the same region state
        // as user. Capture stores are inserted immediately before user.
        for (auto e : parent.GetExpressions()) {
            if (e == &user) {
                break;
            }
            if (Is<StartRegion>(e) || Is<EndRegion>(e)) {
                boundary = e;
            }
        }
        if (boundary != nullptr) {
            alloc.MoveAfter(boundary);
        } else {
            parent.InsertExprIntoHead(alloc);
        }
    };
    placeAllocate(*expr);
    uint64_t index = 0;
    for (auto env : envs) {
        auto store = builder.CreateExpression<StoreElementRef>(
            builder.GetUnitTy(), env, obj, std::vector<uint64_t>{index}, &parent);
        store->MoveBefore(&user);
        index++;
    }

    return expr->GetResult();
}

ClassType* ClosureConversion::GenerateInstantiatedClassType(
    ClassType& autoEnvImplType, const Expression& user, Value& srcFunc)
{
    // The instantiated type args include two parts:
    // 1) args for the generic param of the outer scope decls
    // 2) args for the generic param of func itself
    auto visibleGenericTypes = GetVisibleGenericTypesInClosure(srcFunc);
    auto autoEnvInstTypeArgs = std::vector<Type*>(visibleGenericTypes.begin(), visibleGenericTypes.end());
    if (auto giv = DynamicCast<const GetInstantiateValue*>(&user); giv) {
        auto givInstTypes = giv->GetInstantiateTypes();
        auto funcGenericParamNum = GetFuncGenericTypeParamNum(srcFunc);
        CJC_ASSERT(funcGenericParamNum <= autoEnvInstTypeArgs.size());
        CJC_ASSERT(funcGenericParamNum <= givInstTypes.size());
        size_t instArgsOffset = autoEnvInstTypeArgs.size() - funcGenericParamNum;
        size_t givInstTysOffset = givInstTypes.size() - funcGenericParamNum;
        for (size_t i = 0; i < funcGenericParamNum; ++i) {
            autoEnvInstTypeArgs[instArgsOffset + i] = givInstTypes[givInstTysOffset + i];
        }
        auto instTypeParams = GetInstTypeParamsForCustomTypeDef(givInstTypes, srcFunc);
        for (size_t i = 0; i < instTypeParams.size(); ++i) {
            autoEnvInstTypeArgs[i] = instTypeParams[i];
        }
    } else if (auto apply = DynamicCast<const ApplyBase*>(&user); apply && apply->GetCallee() == &srcFunc) {
        auto& partInstTys = apply->GetInstantiatedTypeArgs();
        CJC_ASSERT(autoEnvInstTypeArgs.size() >= partInstTys.size());
        size_t offset = autoEnvInstTypeArgs.size() - partInstTys.size();
        for (size_t i = offset, j = 0; i < autoEnvInstTypeArgs.size(); ++i, ++j) {
            autoEnvInstTypeArgs[i] = partInstTys[j];
        }
    }
    if (NeedAddThisType(srcFunc)) {
        autoEnvInstTypeArgs.insert(autoEnvInstTypeArgs.begin(), builder.GetType<ThisType>());
    }

    CJC_ASSERT(autoEnvImplType.GetGenericArgs().size() == autoEnvInstTypeArgs.size());
    return builder.GetType<ClassType>(autoEnvImplType.GetClassDef(), autoEnvInstTypeArgs);
}

ClassDef* ClosureConversion::CreateBoxClassDef(Type& type)
{
    auto it = boxClassMap.find(&type);
    if (it != boxClassMap.end()) {
        return it->second;
    }

    auto className = "$Captured_" + type.ToString();
    std::vector<Type*> genericArgTypes;
    GetAllGenericType(type, genericArgTypes);
    auto mangledName = MangleUtils::GetMangledNameOfCompilerAddedClass(className);
    auto classDef =
        builder.CreateClass(INVALID_LOCATION, className, mangledName, package.GetName(), true, false);
    auto classTy = builder.GetType<ClassType>(classDef, genericArgTypes);
    classDef->SetType(*classTy);
    classDef->SetSuperClassTy(*StaticCast<ClassType*>(objClass.GetType()));
    classDef->Set<IsCapturedClassInCC>(true);
    classDef->EnableAttr(Attribute::COMPILER_ADD);
    classDef->EnableAttr(Attribute::NO_REFLECT_INFO);
    if (!genericArgTypes.empty()) {
        classDef->EnableAttr(Attribute::GENERIC);
    }

    AttributeInfo attributeInfo;
    attributeInfo.SetAttr(Attribute::PUBLIC, true);
    auto memberVar = MemberVarInfo {
        .name = "value",
        .type = &type,
        .attributeInfo = attributeInfo,
        .loc = INVALID_LOCATION,
        .outerDef = classDef
    };
    classDef->AddInstanceVar(memberVar);

    boxClassMap.emplace(&type, classDef);
    return classDef;
}

LocalVar* ClosureConversion::CreateBoxClassObj(const LocalVar& env, const ClassDef& classDef)
{
    // The box must live in the same region as the variable it holds, or the runtime write barrier
    // rejects it ("heap object must not reference local object"). Gate on IsLocalRegion() to match
    // SetMemRegion, which opens no region for a modal but `Copyable` capture (`Int64 @local?`).
    auto& loc = env.GetExpr()->GetDebugLocation();
    auto capturedTy = env.GetType()->StripAllRefs();
    auto boxModal = capturedTy->IsLocalRegion(builder) ? capturedTy->GetModalInfo() : ModalInfo{};
    auto classTy = builder.WithModal(classDef.GetType(), boxModal);
    auto retTy = builder.GetType<RefType>(classTy);
    auto obj = builder.CreateExpression<Allocate>(loc, retTy, classTy, env.GetExpr()->GetParentBlock());
    obj->MoveBefore(env.GetExpr());

    return obj->GetResult();
}

void ClosureConversion::ReplaceEnvWithBoxObjMemberVar(LocalVar& env, LocalVar& boxObj, LocalVar& lValue)
{
    auto debugExpr = env.GetDebugExpr();
    for (auto user : env.GetUsers()) {
        if (user->GetExprKind() == CHIR::ExprKind::STORE) {
            auto storeNode = StaticCast<Store*>(user);
            auto base = storeNode->GetValue();
            auto value = builder.CreateExpression<StoreElementRef>(
                builder.GetUnitTy(), base, &boxObj, std::vector<uint64_t>{0}, user->GetParentBlock());
            value->MoveBefore(user);
            user->RemoveSelfFromBlock();
            continue;
        }
        auto value = builder.CreateExpression<GetElementRef>(
            env.GetType(), &boxObj, std::vector<uint64_t>{0}, user->GetParentBlock());
        value->MoveBefore(user);
        user->ReplaceOperand(&env, value->GetResult());
    }
    if (debugExpr != nullptr) {
        auto loc = debugExpr->GetDebugLocation();
        auto newDebug = builder.CreateExpression<Debug>(
            loc, builder.GetUnitTy(), &lValue, debugExpr->GetSrcCodeIdentifier(), debugExpr->GetParentBlock());
        newDebug->MoveBefore(debugExpr);
        debugExpr->RemoveSelfFromBlock();
    }
    if (opts.chirDebugOptimizer) {
        PrintMutableVarInfo(env.GetExpr()->GetDebugLocation().GetBeginPos());
    }
    env.GetExpr()->RemoveSelfFromBlock();
}

std::pair<LocalVar*, LocalVar*> ClosureConversion::SetBoxClassAsMutableVar(
    LocalVar& rValue, const std::string& srcCodeIdentifier)
{
    auto retTy = builder.GetType<RefType>(rValue.GetType());
    auto lValue = builder.CreateExpression<Allocate>(retTy, rValue.GetType(), rValue.GetExpr()->GetParentBlock());
    lValue->GetResult()->SetSrcCodeIdentifier(srcCodeIdentifier);
    lValue->MoveAfter(rValue.GetExpr());
    auto asg =
        builder.CreateExpression<Store>(builder.GetUnitTy(), &rValue, lValue->GetResult(), lValue->GetParentBlock());
    asg->MoveAfter(lValue);
    auto load = builder.CreateExpression<Load>(rValue.GetType(), lValue->GetResult(), asg->GetParentBlock());
    load->MoveAfter(asg);
    return {lValue->GetResult(), load->GetResult()};
}

Value* ClosureConversion::BoxMutableVar(LocalVar& env)
{
    // let a: Class-$BOX_xxx = $BOX_xxx()
    auto classDef = CreateBoxClassDef(*StaticCast<RefType*>(env.GetType())->GetBaseType());
    auto boxObj = CreateBoxClassObj(env, *classDef);
    LocalVar* allocRes = boxObj;
    // if not use `-g`, we generate less expressions to improve runtime performance
    if (opts.enableCompileDebug) {
        // var a: Class-$BOX_xxx = $BOX_xxx()
        auto [lValue, rValue] = SetBoxClassAsMutableVar(*boxObj, env.GetSrcCodeIdentifier());
        allocRes = lValue;
        boxObj = rValue;
    }
    ReplaceEnvWithBoxObjMemberVar(env, *boxObj, *allocRes);

    return boxObj;
}

std::vector<Value*> ClosureConversion::BoxAllMutableVars(const std::vector<Value*>& rawEnvs)
{
    std::vector<Value*> boxedEnvs;
    for (auto env : rawEnvs) {
        if (IsMutableVarType(*env)) {
            // only LocalVar and Parameter can be environment, but Parameter is read only, can't be mutable var
            CJC_ASSERT(env->IsLocalVar());
            boxedEnvs.emplace_back(BoxMutableVar(*StaticCast<LocalVar*>(env)));
        } else {
            boxedEnvs.emplace_back(env);
        }
    }

    return boxedEnvs;
}

void ClosureConversion::LiftNestedFunctionWithCFuncType(Lambda& nestedFunc)
{
    const auto& loc = nestedFunc.GetResult()->GetDebugLocation();
    // move lambda to global function
    auto globalFuncId = GenerateGlobalFuncIdentifier(nestedFunc);
    auto genericParamTypes = nestedFunc.GetGenericTypeParams();
    auto globalFunc = builder.CreateFunction(StaticCast<FuncType*>(nestedFunc.GetResult()->GetType()),
    globalFuncId, nestedFunc.GetSrcCodeIdentifier(), "", package.GetName(), genericParamTypes);
    globalFunc->SetDebugLocation(loc);
    // After globalFunc is used, new localId needs to be generated based on the ID in oldFunc during subsequent
    // optimization. Otherwise, duplicate IDs may exist. Therefore, the ID in oldFunc is transferred to globalFunc.
    CJC_NULLPTR_CHECK(nestedFunc.GetBody()->GetTopLevelFunc());
    globalFunc->InheritIDFromFunc(*nestedFunc.GetBody()->GetTopLevelFunc());
    globalFunc->InitBody(*nestedFunc.GetBody());
    SetLiftedLambdaAttr(*globalFunc, nestedFunc);
    auto sigInfo = FuncSigInfo{
        .funcName = nestedFunc.GetSrcCodeIdentifier(),
        .funcType = nestedFunc.GetFuncType(),
        .genericTypeParams = nestedFunc.GetGenericTypeParams()
    };
    globalFunc->SetOriginalLambdaInfo(sigInfo);
    globalFunc->SetReturnValue(*nestedFunc.GetReturnValue());
    convertedCache.emplace(&nestedFunc, globalFunc);

    // set args of global function
    for (auto arg : nestedFunc.GetParams()) {
        globalFunc->AddParam(*arg);
    }

    for (auto user : nestedFunc.GetResult()->GetUsers()) {
        user->ReplaceOperand(nestedFunc.GetResult(), globalFunc);
    }
    nestedFunc.RemoveSelfFromBlock();
}

void ClosureConversion::RecordDuplicateLambdaName(const Lambda& func)
{
    auto it = duplicateLambdaName.find(func.GetIdentifier());
    if (it == duplicateLambdaName.end()) {
        duplicateLambdaName.emplace(func.GetIdentifier(), 0);
    } else {
        it->second++;
    }
}

bool ClosureConversion::LambdaCanBeInlined(const Expression& user, const Function& lambda)
{
    if (user.GetExprKind() != CHIR::ExprKind::APPLY) {
        return false;
    }
    auto callee = StaticCast<const Apply&>(user).GetCallee();
    // must be callee of apply
    if (&lambda != callee) {
        return false;
    }

    bool isRecursive = false;
    auto preVisit = [&callee, &isRecursive](Expression& e) {
        if (auto apply = DynamicCast<ApplyBase*>(&e); apply && apply->GetCallee() == callee) {
            isRecursive = true;
            return VisitResult::STOP;
        }
        return VisitResult::CONTINUE;
    };
    Visitor::Visit(*StaticCast<Function*>(callee), preVisit);

    // recursive function doesn't need to be inlined
    return !isRecursive;
}

void ClosureConversion::DoFunctionInlineForLambda()
{
    if (!opts.IsOptimizationExisted(GlobalOptions::OptimizationFlag::FUNC_INLINING)) {
        return;
    }
    auto funcInline = FunctionInline(builder, GlobalOptions::OptimizationLevel::O2, opts.chirDebugOptimizer);
    for (auto& it : autoEnvImplDefs) {
        for (auto lambda : it.second->GetMethods()) {
            // after inlining generic virtual func, we should remvoe Box and Unbox expr, we will do it later
            if (lambda->GetSrcCodeIdentifier() == GENERIC_VIRTUAL_FUNC) {
                continue;
            }
            for (auto user : lambda->GetUsers()) {
                if (LambdaCanBeInlined(*user, *lambda)) {
                    funcInline.DoFunctionInline(*StaticCast<Apply*>(user), "functionInlineForLambda");
                }
            }
        }
    }
}

ClassDef* ClosureConversion::GetOrCreateAutoEnvBaseDef(const FuncType& funcType)
{
    // Strip FuncType-level modal so Instantiated AutoEnv class names stay modal-free
    // (`$Ci...` not `$Ci...!`); callers apply modal on the resulting ClassType via WithModal.
    auto& dataFuncType = *StaticCast<FuncType*>(funcType.GetDataType(builder));
    auto autoEnvBaseDef = GetOrCreateGenericAutoEnvBaseDef(dataFuncType);
    if (!dataFuncType.IsGenericRelated()) {
        autoEnvBaseDef = GetOrCreateInstAutoEnvBaseDef(dataFuncType, *autoEnvBaseDef);
    }
    return autoEnvBaseDef;
}

void ClosureConversion::InlineLambda(const std::vector<Lambda*>& funcs)
{
    Utils::ProfileRecorder recorder("ClosureConversion", "InlineLambda");
    LambdaInline(builder, opts).InlineLambda(funcs);
}

void ClosureConversion::ConvertNestedFunctions(const std::vector<Lambda*>& funcs)
{
    Utils::ProfileRecorder recorder("ClosureConversion", "ConvertNestedFunctions");
    for (auto func : funcs) {
        RecordDuplicateLambdaName(*func);
        if (func->GetFuncType()->IsCFunc()) {
            LiftNestedFunctionWithCFuncType(*func);
            continue;
        }
        auto rawEnvs = func->GetCapturedVariables();
        auto boxedEnvs = BoxAllMutableVars(rawEnvs);
        auto autoEnvBaseDef = GetOrCreateAutoEnvBaseDef(*func->GetFuncType());
        auto autoEnvImplDef = GetOrCreateAutoEnvImplDef(*func, *autoEnvBaseDef, boxedEnvs);
        // `users` may be refreshed after the above processes.
        auto users = func->GetResult()->GetUsers();
        for (auto user : users) {
            ReplaceUserPoint(*func, *user, boxedEnvs, *autoEnvImplDef);
        }
        if (opts.chirDebugOptimizer) {
            PrintNestedFuncInfo(func->GetDebugLocation().GetBeginPos());
        }
        RemoveGetInstantiateValue(users);
        func->RemoveSelfFromBlock();
    }

    DoFunctionInlineForLambda();
}

std::vector<Type*> ClosureConversion::ConvertArgsType(const std::vector<Type*>& types)
{
    std::vector<Type*> argsType;
    argsType.reserve(types.size());
    for (const auto ty : types) {
        argsType.emplace_back(ConvertTypeToClosureType(*ty));
    }
    return argsType;
}

Type* ClosureConversion::ConvertTupleType(const TupleType& type)
{
    return builder.GetType<TupleType>(ConvertArgsType(type.GetElementTypes()), type.GetModalInfo());
}

Type* ClosureConversion::ConvertFuncType(const FuncType& type)
{
    // AutoEnv ClassDef must not depend on the FuncType's own modal (e.g. @local!); otherwise
    // mangling creates a distinct `$Ci...!` class that cannot subtype `$Cg @local!`.
    auto& dataFuncType = *StaticCast<FuncType*>(type.GetDataType(builder));
    auto autoEnvBaseDef = GetOrCreateGenericAutoEnvBaseDef(dataFuncType);
    auto convertedFuncType = ConvertFuncArgsAndRetType(dataFuncType);
    auto autoEnvTy = InstantiateAutoEnvBaseType(*autoEnvBaseDef, *convertedFuncType, builder);
    autoEnvTy = StaticCast<ClassType*>(builder.WithModal(autoEnvTy, type.GetModalInfo()));
    return builder.GetType<RefType>(autoEnvTy);
}

Type* ClosureConversion::ConvertEnumType(const EnumType& type)
{
    return builder.GetType<EnumType>(type.GetEnumDef(), ConvertArgsType(type.GetGenericArgs()), type.GetModalInfo());
}

Type* ClosureConversion::ConvertStructType(const StructType& type)
{
    return builder.GetType<StructType>(
        type.GetStructDef(), ConvertArgsType(type.GetGenericArgs()), type.GetModalInfo());
}

Type* ClosureConversion::ConvertClassType(const ClassType& type)
{
    return builder.GetType<ClassType>(
        type.GetClassDef(), ConvertArgsType(type.GetGenericArgs()), type.GetModalInfo());
}

Type* ClosureConversion::ConvertRawArrayType(const RawArrayType& type)
{
    return builder.GetType<RawArrayType>(
        ConvertTypeToClosureType(*type.GetElementType()), type.GetDims(), type.GetModalInfo());
}

Type* ClosureConversion::ConvertVArrayType(const VArrayType& type)
{
    return builder.GetType<VArrayType>(
        ConvertTypeToClosureType(*type.GetElementType()), type.GetSize(), type.GetModalInfo());
}

Type* ClosureConversion::ConvertCPointerType(const CPointerType& type)
{
    return builder.GetType<CPointerType>(ConvertTypeToClosureType(*type.GetElementType()), type.GetModalInfo());
}

Type* ClosureConversion::ConvertRefType(const RefType& type)
{
    return builder.GetType<RefType>(ConvertTypeToClosureType(*type.GetBaseType()));
}

Type* ClosureConversion::ConvertBoxType(const BoxType& type)
{
    return builder.GetType<BoxType>(ConvertTypeToClosureType(*type.GetBaseType()));
}

Type* ClosureConversion::ConvertCompositionalType(const Type& type)
{
    Type* curConvertedTy = nullptr;
    switch (type.GetTypeKind()) {
        case Type::TypeKind::TYPE_TUPLE:
            curConvertedTy = ConvertTupleType(StaticCast<const TupleType&>(type));
            break;
        case Type::TypeKind::TYPE_FUNC:
            curConvertedTy = ConvertFuncType(StaticCast<const FuncType&>(type));
            break;
        case Type::TypeKind::TYPE_ENUM:
            curConvertedTy = ConvertEnumType(StaticCast<const EnumType&>(type));
            break;
        case Type::TypeKind::TYPE_STRUCT:
            curConvertedTy = ConvertStructType(StaticCast<const StructType&>(type));
            break;
        case Type::TypeKind::TYPE_CLASS:
            curConvertedTy = ConvertClassType(StaticCast<const ClassType&>(type));
            break;
        case Type::TypeKind::TYPE_RAWARRAY:
            curConvertedTy = ConvertRawArrayType(StaticCast<const RawArrayType&>(type));
            break;
        case Type::TypeKind::TYPE_VARRAY:
            curConvertedTy = ConvertVArrayType(StaticCast<const VArrayType&>(type));
            break;
        case Type::TypeKind::TYPE_CPOINTER:
            curConvertedTy = ConvertCPointerType(StaticCast<const CPointerType&>(type));
            break;
        case Type::TypeKind::TYPE_REFTYPE:
            curConvertedTy = ConvertRefType(StaticCast<const RefType&>(type));
            break;
        case Type::TypeKind::TYPE_BOXTYPE:
            curConvertedTy = ConvertBoxType(StaticCast<const BoxType&>(type));
            break;
        default:
            CJC_ABORT();
    }
    CJC_NULLPTR_CHECK(curConvertedTy);
    return curConvertedTy;
}

Type* ClosureConversion::ConvertTypeToClosureType(Type& type)
{
    // case 1: just return original type
    if (type.IsPrimitive() || type.IsInvalid() || type.IsAny() || type.IsVoid() ||
        type.IsCFunc() || type.IsCString() || type.IsThis()) {
        return &type;
    }

    // case 2: store generic type and convert later
    if (type.IsGeneric()) {
        needConvertedGenericTys.emplace(StaticCast<GenericType*>(&type));
        return &type;
    }

    const auto tyCollected = typeConvertMap.find(&type);
    if (tyCollected != typeConvertMap.end()) {
        return tyCollected->second;
    }

    // case 3: compositional type
    auto curConvertedTy = ConvertCompositionalType(type);
    typeConvertMap[&type] = curConvertedTy;

    return curConvertedTy;
}

FuncType* ClosureConversion::ConvertFuncArgsAndRetType(const FuncType& oldFuncTy)
{
    std::vector<Type*> newArgsTy;
    for (auto ty : oldFuncTy.GetParamTypes()) {
        newArgsTy.emplace_back(ConvertTypeToClosureType(*ty));
    }
    auto newRetTy = ConvertTypeToClosureType(*oldFuncTy.GetReturnType());
    return builder.GetType<FuncType>(newArgsTy, newRetTy, oldFuncTy.HasVarArg(), oldFuncTy.IsCFunc());
}

void ClosureConversion::LiftGenericTypes()
{
    // we can't set upper bounds in `ConvertCompositionalType`, it will cause unlimited recursion
    // e.g. interface A<T> where T <: A<T>
    auto temp = needConvertedGenericTys;
    for (auto ty : temp) {
        std::vector<Type*> newUpperBounds;
        for (auto upperBound : ty->GetUpperBounds()) {
            newUpperBounds.emplace_back(ConvertTypeToClosureType(*upperBound));
        }
        ty->SetUpperBounds(newUpperBounds);
    }
}

void ClosureConversion::LiftType()
{
    Utils::ProfileRecorder recorder("ClosureConversion", "LiftType");
    ConvertTypeFunc convertTypeToClosure = [this](Type& type) {
        return ConvertTypeToClosureType(type);
    };
    ConvertTypeFunc convertTypeToInstBase = [this, &convertTypeToClosure, &convertTypeToInstBase](Type& type) {
        auto& funcType = StaticCast<FuncType&>(type);
        auto modal = funcType.GetModalInfo();
        auto& dataFuncType = *StaticCast<FuncType*>(funcType.GetDataType(builder));
        auto autoEnvBaseDef = GetOrCreateAutoEnvBaseDef(dataFuncType);
        TypeConverterForCC converter(convertTypeToClosure, convertTypeToInstBase, builder);
        LiftCustomDefType(*autoEnvBaseDef, converter);
        auto convertedFuncType = ConvertFuncArgsAndRetType(dataFuncType);
        auto autoEnvTy = InstantiateAutoEnvBaseType(*autoEnvBaseDef, *convertedFuncType, builder);
        autoEnvTy = StaticCast<ClassType*>(builder.WithModal(autoEnvTy, modal));
        return builder.GetType<RefType>(autoEnvTy);
    };
    TypeConverterForCC converter(convertTypeToClosure, convertTypeToInstBase, builder);
    auto preVisit = [&converter](Expression& e) {
        converter.VisitExpr(e);
        return VisitResult::CONTINUE;
    };
    for (auto func : package.GetGlobalFunctions(true)) {
        if (func->GetBody()) {
            Visitor::Visit(*func, preVisit);
        }
        converter.VisitValue(*func);
    }
    for (auto var : package.GetGlobalVars()) {
        converter.VisitValue(*var);
    }

    for (auto def : package.GetAllCustomTypeDef()) {
        if (def->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        converter.VisitDef(*def);
    }

    LiftGenericTypes();
    for (auto type : builder.GetAllCustomTypes()) {
        type->ResetAllInstantiatedType();
    }
}

ClassDef* ClosureConversion::GetOrCreateGenericAutoEnvBaseDef(const FuncType& funcType)
{
    auto className = CHIRMangling::ClosureConversion::GenerateGenericBaseClassMangleName(funcType);
    auto it = genericAutoEnvBaseDefs.find(className);
    if (it != genericAutoEnvBaseDefs.end()) {
        return it->second;
    }

    /*
        abstract class $Auto_Env_Base_param_n<T0, T1, ... Tn> <: core.Object {
            public func $VirtualFuncInCC(p0: T0, p1: T1, ...): Tn
        }
    */
    // create generic type params
    std::vector<Type*> genericTypeParams;
    auto paramNum = funcType.GetParamTypes().size();
    auto paramTypePrefix = "ccbase_p" + std::to_string(paramNum) + "_";
    for (size_t i = 0; i < paramNum; ++i) {
        auto paramTypeName = paramTypePrefix + std::to_string(i);
        genericTypeParams.emplace_back(builder.GetType<GenericType>(paramTypeName, paramTypeName));
    }
    auto returnTypeName = "ccbase_r" + std::to_string(paramNum);
    genericTypeParams.emplace_back(builder.GetType<GenericType>(returnTypeName, returnTypeName));

    // create class def
    auto classDef = builder.CreateClass(INVALID_LOCATION, "", className, package.GetName(), true, false);
    auto classTy = builder.GetType<ClassType>(classDef, genericTypeParams);
    classDef->SetType(*classTy);

    // set attribute
    SetAutoEnvBaseDefAttr(*classDef);
    classDef->EnableAttr(Attribute::GENERIC);

    // add abstract method
    auto paramTypes = funcType.GetParamTypes();
    for (size_t i = 0; i < paramNum; ++i) {
        genericTypeParams[i] = builder.WithModal(genericTypeParams[i], paramTypes[i]->StripAllRefs()->GetModalInfo());
    }
    genericTypeParams.back() =
        builder.WithModal(genericTypeParams.back(), funcType.GetReturnType()->StripAllRefs()->GetModalInfo());
    CreateVirtualFuncInAutoEnvBaseDef(*classDef, GENERIC_VIRTUAL_FUNC, genericTypeParams, builder);

    // cache class def
    genericAutoEnvBaseDefs.emplace(className, classDef);

    return classDef;
}

void ClosureConversion::CreateGenericOverrideMethodInAutoEnvImplDef(ClassDef& autoEnvImplDef, Function& srcFunc,
    const std::unordered_map<const GenericType*, Type*>& originalTypeToNewType)
{
    // create new func type
    auto srcFuncParamTypesAndRetType = srcFunc.GetType()->GetTypeArgs();
    if (srcFunc.GetFuncKind() == FuncKind::LAMBDA) {
        // first param in lambda is `env`
        srcFuncParamTypesAndRetType.erase(srcFuncParamTypesAndRetType.begin());
    }
    auto [newFuncParamTypes, newFuncRetType] = CreateFuncTypeWithBoxType(
        autoEnvImplDef, srcFuncParamTypesAndRetType, originalTypeToNewType, builder);
    auto classRefTy = builder.GetType<RefType>(autoEnvImplDef.GetType());
    newFuncParamTypes.insert(newFuncParamTypes.begin(), classRefTy);
    auto newFuncTy = builder.GetType<FuncType>(newFuncParamTypes, newFuncRetType);

    // create override func
    auto mangledName = CHIRMangling::ClosureConversion::GenerateGenericOverrideFuncMangleName(srcFunc);
    auto debugLoc = IsArkInteropLambdaSignature(srcFunc) ? srcFunc.GetDebugLocation() : INVALID_LOCATION;
    auto newFunc = builder.CreateFunction(newFuncTy, mangledName, GENERIC_VIRTUAL_FUNC, "", package.GetName());
    newFunc->SetDebugLocation(debugLoc);
    autoEnvImplDef.AddMethod(newFunc);

    // set attribute
    SetMemberMethodAttr(*newFunc, srcFunc.TestAttr(Attribute::CONST));

    // create func body
    auto blockGroup = builder.CreateBlockGroup(*newFunc);
    newFunc->InitBody(*blockGroup);
    auto entry = builder.CreateBlock(blockGroup);
    blockGroup->SetEntryBlock(entry);

    // create parameters
    for (auto paramTy : newFuncParamTypes) {
        builder.CreateParameter(paramTy, INVALID_LOCATION, *newFunc);
    }

    // create return value
    auto retRefTy = builder.GetType<RefType>(newFuncRetType);
    auto retVal = CreateAndAppendExpression<Allocate>(builder, retRefTy, newFuncRetType, entry);
    newFunc->SetReturnValue(*retVal->GetResult());

    auto expectedParamTypes = srcFunc.GetFuncType()->GetParamTypes();
    for (size_t i = 0; i < expectedParamTypes.size(); ++i) {
        expectedParamTypes[i] = ReplaceRawGenericArgType(*expectedParamTypes[i], originalTypeToNewType, builder);
    }
    auto& params = newFunc->GetParams();
    std::vector<Value*> applyArgs;
    size_t offset = srcFunc.GetFuncKind() == FuncKind::LAMBDA ? 0 : 1;
    CJC_ASSERT(expectedParamTypes.size() == params.size() - offset);
    for (size_t i = offset; i < params.size(); ++i) {
        /**
         *  we only need to add TypeCast in `$GenericVirtualFunc`, not in `$InstVirtualFunc`,
         *  because we need a $AutoEnvWrapperClass here, we can view an example:
         *  func foo<P>(x:P) { return () }
         *  func segFault<P>(lam: ((P) -> Unit) -> Unit): Unit {
         *      lam(foo<P>)
         *  }
         *  func zoo(t:((Int64) -> Unit)) {
         *      t(0)
         *  }
         *  main() {
         *      segFault<Int64>(zoo)
         *  }
         *  ---------------- after closure conversion, it should be:
         *  abstract class autoEnv_generic<T1, T2> {
         *      open public func $GenericVirtualFunc(a: T1): T2
         *  }
         *  abstract class autoEnv_inst_Int64_Unit <: autoEnv_generic<Int64, Unit> {
         *      open public func $InstVirtualFunc(a: Int64): Unit
         *  }
         *  abstract class autoEnv_inst_Int64_Unit_Unit <: autoEnv_generic<autoEnv_generic<Int64, Unit>, Unit> {
         *      open public func $InstVirtualFunc(a: autoEnv_inst_Int64_Unit): Unit
         *  }
         *  class autoEnvWrapper <: autoEnv_inst_Int64_Unit_Unit {
         *      let v: autoEnv_generic<autoEnv_generic<Int64, Unit>, Unit>
         *      public func $GenericVirtualFunc(a: T1): T2 {
         *          return v.$GenericVirtualFunc(a)
         *      }
         *      public func $InstVirtualFunc(a: autoEnv_generic<Int64, Unit>): Unit {
         *          return unbox($GenericVirtualFunc(box(a)))
         *      }
         *  }
         *  class autoEnv_inst_Int64_Unit_Unit_Unit <: autoEnv_generic<autoEnv_generic<autoEnv_generic<Int64, Unit>, Unit>, Unit> {
         *      public func $InstVirtualFunc(a: autoEnv_inst_Int64_Unit_Unit): Unit
         *  }
         *  class autoEnv_zoo <: autoEnv_inst_Int64_Unit_Unit_Unit {
         *      public func $GenericVirtualFunc(a: autoEnv_generic<autoEnv_generic<Int64, Unit>, Unit>): T2 {
         *          let w = autoEnvWrapper()  // we need a wrapper class here
         *          w.v = a
         *          let p: autoEnv_inst_Int64_Unit_Unit = TypeCast(w)
         *          return box(zoo(p))
         *      }
         *      public func $InstVirtualFunc(a: autoEnv_inst_Int64_Unit_Unit): Unit {
         *          return zoo(a)
         *      }
         *  }
         *  class autoEnv_foo<P> <: autoEnv_generic<P, Unit> {
         *      public func $GenericVirtualFunc(a: P): T2 {
         *          let r: Unit = foo<P>(a)
         *          return box(r)
         *      }
         *  }
         *  func segFault<P>(lam: autoEnv_generic<autoEnv_generic<Int64, Unit>, Unit>): Unit {
         *      let a = autoEnv_foo()
         *      lam.$GenericVirtualFunc(a)
         *  }
         *  func zoo(t:autoEnv_inst_Int64_Unit) {
         *      t.$InstVirtualFunc(0)
         *  }
         *  main() {
         *      let a = autoEnv_zoo()
         *      segFault<Int64>(a)
         *  }
         */
        auto pType = params[i]->GetType();
        if (pType->IsCJFunc()) {
            CJC_ASSERT(expectedParamTypes[i - offset] == pType);
            auto typecast = builder.CreateExpression<ClassStaticCast>(pType, params[i], entry);
            entry->AppendExpression(typecast);
            applyArgs.emplace_back(typecast->GetResult());
        } else {
            auto [castedParam, castedParamExprs] = TypeCastOrBoxIfNeeded(
                *params[i], *expectedParamTypes[i - offset], builder, *entry, INVALID_LOCATION);
            entry->AppendExpressions(castedParamExprs);
            applyArgs.emplace_back(castedParam);
        }
    }
    auto applyRetType =
        ReplaceRawGenericArgType(*srcFunc.GetFuncType()->GetReturnType(), originalTypeToNewType, builder);
    std::vector<Type*> instTyArgs;
    for (auto ty : srcFunc.GetGenericTypeParams()) {
        instTyArgs.emplace_back(ReplaceRawGenericArgType(*ty, originalTypeToNewType, builder));
    }
    Type* thisTy = srcFunc.GetParentCustomTypeOrExtendedType();
    if (thisTy != nullptr) {
        thisTy = ReplaceRawGenericArgType(*thisTy, originalTypeToNewType, builder);
    }
    // this type equal to parent type
    auto callSrcFunc = CreateAndAppendExpression<Apply>(builder, applyRetType, &srcFunc, FuncCallContext{
        .args = applyArgs,
        .instTypeArgs = instTyArgs,
        .thisType = thisTy}, entry);
    if (IsArkInteropLambdaSignature(srcFunc)) {
        callSrcFunc->SetDebugLocation(srcFunc.GetDebugLocation());
    }
    auto [applyRes, applyResExprs] = TypeCastOrBoxIfNeeded(
        *callSrcFunc->GetResult(), *newFuncRetType, builder, *entry, INVALID_LOCATION);
    entry->AppendExpressions(applyResExprs);

    // store return value and exit
    CreateAndAppendExpression<Store>(
        builder, builder.GetType<UnitType>(), applyRes, retVal->GetResult(), entry);
    CreateAndAppendTerminator<Exit>(builder, entry);
}

void ClosureConversion::CreateInstOverrideMethodInAutoEnvImplDef(ClassDef& autoEnvImplDef,
    Function& srcFunc, const std::unordered_map<const GenericType*, Type*>& originalTypeToNewType)
{
    if (FuncTypeHasGenericT(srcFunc)) {
        return;
    }
    // create new func type
    auto newFuncParamTypes = srcFunc.GetFuncType()->GetParamTypes();
    auto classRefTy = builder.GetType<RefType>(autoEnvImplDef.GetType());
    if (srcFunc.GetFuncKind() != FuncKind::LAMBDA) {
        newFuncParamTypes.insert(newFuncParamTypes.begin(), classRefTy);
    }
    auto newFuncRetType = srcFunc.GetFuncType()->GetReturnType();
    auto newFuncTy = builder.GetType<FuncType>(newFuncParamTypes, newFuncRetType);

    // create override func
    auto mangledName = CHIRMangling::ClosureConversion::GenerateInstOverrideFuncMangleName(srcFunc);
    auto debugLoc = IsArkInteropLambdaSignature(srcFunc) ? srcFunc.GetDebugLocation() : INVALID_LOCATION;
    auto newFunc = builder.CreateFunction(newFuncTy, mangledName, INST_VIRTUAL_FUNC, "", package.GetName());
    newFunc->SetDebugLocation(debugLoc);
    autoEnvImplDef.AddMethod(newFunc);

    // set attribute
    SetMemberMethodAttr(*newFunc, srcFunc.TestAttr(Attribute::CONST));

    // create func body
    auto blockGroup = builder.CreateBlockGroup(*newFunc);
    newFunc->InitBody(*blockGroup);
    auto entry = builder.CreateBlock(blockGroup);
    blockGroup->SetEntryBlock(entry);

    // create parameters
    for (auto paramTy : newFuncParamTypes) {
        builder.CreateParameter(paramTy, INVALID_LOCATION, *newFunc);
    }

    // create return value
    auto retRefTy = builder.GetType<RefType>(newFuncRetType);
    auto retVal = CreateAndAppendExpression<Allocate>(builder, retRefTy, newFuncRetType, entry);
    newFunc->SetReturnValue(*retVal->GetResult());

    // call src function
    auto& params = newFunc->GetParams();
    long offset = srcFunc.GetFuncKind() == FuncKind::LAMBDA ? 0 : 1;
    std::vector<Value*> applyArgs(params.begin() + offset, params.end());
    std::vector<Type*> instTyArgs;
    for (auto ty : srcFunc.GetGenericTypeParams()) {
        instTyArgs.emplace_back(ReplaceRawGenericArgType(*ty, originalTypeToNewType, builder));
    }
    Type* thisTy = srcFunc.GetParentCustomTypeOrExtendedType();
    if (thisTy != nullptr) {
        thisTy = ReplaceRawGenericArgType(*thisTy, originalTypeToNewType, builder);
    }
    auto callSrcFunc = CreateAndAppendExpression<Apply>(builder, newFuncRetType, &srcFunc, FuncCallContext{
        .args = applyArgs,
        .instTypeArgs = instTyArgs,
        .thisType = thisTy}, entry);
    if (IsArkInteropLambdaSignature(srcFunc)) {
        callSrcFunc->SetDebugLocation(srcFunc.GetDebugLocation());
    }
    // store return value and exit
    CreateAndAppendExpression<Store>(
        builder, builder.GetType<UnitType>(), callSrcFunc->GetResult(), retVal->GetResult(), entry);
    CreateAndAppendTerminator<Exit>(builder, entry);
}

void ClosureConversion::CreateMemberVarInAutoEnvImplDef(ClassDef& parentClass,
    const std::vector<Value*>& boxedEnvs, const std::unordered_map<const GenericType*, Type*>& originalTypeToNewType)
{
    AttributeInfo attributeInfo;
    attributeInfo.SetAttr(Attribute::PUBLIC, true);
    for (size_t i = 0; i < boxedEnvs.size(); ++i) {
        // 1. get member var's location
        DebugLocation loc;
        if (auto localVar = DynamicCast<LocalVar*>(boxedEnvs[i])) {
            loc = localVar->GetExpr()->GetDebugLocation();
        } else if (auto param = DynamicCast<Parameter*>(boxedEnvs[i]); param && param->GetDebugExpr()) {
            // param may be copied in function inline, then it doesn't have Debug
            loc = param->GetDebugExpr()->GetDebugLocation();
        }

        // 2. get member var's type
        auto memberTy = boxedEnvs[i]->GetType();
        if (IsMutableVarType(*boxedEnvs[i])) {
            memberTy = StaticCast<RefType*>(boxedEnvs[i]->GetType())->GetBaseType();
        }
        memberTy = ReplaceRawGenericArgType(*memberTy, originalTypeToNewType, builder);

        // 3. get member var's name
        auto memberName = GenerateSrcCodeIdentifier(*boxedEnvs[i]);

        // 4. add member var
        auto memberVar = MemberVarInfo {
            .name = std::move(memberName),
            .type = memberTy,
            .attributeInfo = attributeInfo,
            .loc = loc,
            .outerDef = &parentClass
        };
        parentClass.AddInstanceVar(memberVar);
    }
}

// only create shell, member func and member var will be added in next step
ClassDef* ClosureConversion::CreateAutoEnvImplDef(const std::string& className,
    const std::vector<GenericType*>& genericTypes, const Value& srcFunc, ClassDef& superClassDef,
    std::unordered_map<const GenericType*, Type*>& originalTypeToNewType)
{
    // 1. create generic type params
    std::vector<Type*> classGenericTypeParams;
    classGenericTypeParams.reserve(genericTypes.size());
    auto genericTypePrefix = className + "_";
    for (size_t i = 0; i < genericTypes.size(); ++i) {
        auto typeName = genericTypePrefix + std::to_string(i);
        auto newGenericType = builder.GetType<GenericType>(typeName, genericTypes[i]->GetSrcCodeIdentifier());
        classGenericTypeParams.emplace_back(newGenericType);
        originalTypeToNewType.emplace(genericTypes[i], newGenericType);
    }
    /**
     * maybe upper bounds have `T`, we need to replace the old `T` with the new `T`, e.g.
     *  func foo<T>() where T <: Option<T> {
     *      func goo() {} // create AutoEnvImpl def
     *  }
     *
     *  class AutoEnvImpl<U> <: AutoEnvBase where U <: Option<U> {}
     *                                            ^^^^^^^^^^^^^^ it shouldn't be `U <: Option<T>`
     */
    for (size_t i = 0; i < classGenericTypeParams.size(); ++i) {
        std::vector<Type*> newUpperBounds;
        auto genericType = StaticCast<GenericType*>(classGenericTypeParams[i]);
        if (genericType->GetSrcCodeIdentifier() == GENERIC_THIS_SRC_NAME) {
            auto parentCustomType = GetTopLevelFunc(srcFunc)->GetParentCustomTypeDef()->GetType();
            auto parentRef = builder.GetType<RefType>(parentCustomType);
            newUpperBounds.emplace_back(ReplaceRawGenericArgType(*parentRef, originalTypeToNewType, builder));
        } else {
            for (auto type : genericTypes[i]->GetUpperBounds()) {
                newUpperBounds.emplace_back(ReplaceRawGenericArgType(*type, originalTypeToNewType, builder));
            }
        }
        genericType->SetUpperBounds(newUpperBounds);
    }

    // 2. create class def
    auto classDef = builder.CreateClass(INVALID_LOCATION, "", className, package.GetName(), true, false);
    auto classTy = builder.GetType<ClassType>(classDef, classGenericTypeParams);
    classDef->SetType(*classTy);

    // 3. set super type
    std::vector<Type*> superClassGenericArgs;
    auto memberFuncType = StaticCast<FuncType*>(srcFunc.GetType());
    if (memberFuncType->IsGenericRelated()) {
        for (auto paramTy : memberFuncType->GetParamTypes()) {
            superClassGenericArgs.emplace_back(
                ReplaceRawGenericArgType(*paramTy->GetDataType(builder), originalTypeToNewType, builder));
        }
        auto retType = memberFuncType->GetReturnType();
        superClassGenericArgs.emplace_back(
            ReplaceRawGenericArgType(*retType->GetDataType(builder), originalTypeToNewType, builder));
    }
    /**
     * if func type is generic related, the class `AutoEnvImpl` inherits `AutoEnvGenericBase<...>`,
     * otherwise, class `AutoEnvImpl` inherits `AutoEnvInstBase` which don't have generic args
     */
    auto superClassTy = builder.GetType<ClassType>(&superClassDef, superClassGenericArgs);
    classDef->SetSuperClassTy(*superClassTy);

    // 4. set attribute
    SetAutoEnvImplDefAttr(*classDef);
    if (!classGenericTypeParams.empty()) {
        classDef->EnableAttr(Attribute::GENERIC);
    }

    return classDef;
}

ClassDef* ClosureConversion::GetOrCreateAutoEnvImplDef(Function& func, ClassDef& superClassDef)
{
    auto className = CHIRMangling::ClosureConversion::GenerateGlobalImplClassMangleName(func);
    auto it = autoEnvImplDefs.find(className);
    if (it != autoEnvImplDefs.end()) {
        return it->second;
    }

    /*
    1. if func is nothing to do with generic type, like: func foo(a: Int32): Bool, then class def is like:
        class $Auto_Env_fooMangleName <: $Auto_Env_Base_param_1<Int32, Bool> {
            public override func fooMangleName_suffix(p0: Int32): Bool { // srcCodeIdentifier: $VirtualFuncInCC
                return foo(p0)
            }
        }

    2. if func is related with generic type, then collect all visiable generic types as class def's generic type params
        2.1 if func's params type and return type are nothing to do with generic type, like: foo<T>(a: Int32): Bool
            then class def is like:
            class $Auto_Env_fooMangleName<U> <: $Auto_Env_Base_param_1<Int32, Bool> {
                public override func fooMangleName_suffix(p0: Int32): Bool { // srcCodeIdentifier: $VirtualFuncInCC
                    return foo<U>(p0)
                }
            }
            note: declared new generic type in class def, use `U` as instantiated type args to call func foo
        2.2 if func's params type or return type is related with generic type, like: foo<T1>(a: T0): T1, and T0
            is declared in foo's outer decl, assume it's a struct decl named `S`, then class def is like:
            class $Auto_Env_fooMangleName<U0, U1> <: $Auto_Env_Base_param_1<U0, U1> {
                public override func fooMangleName_suffix(p0: U0): U1 { // srcCodeIdentifier: $VirtualFuncInCC
                    return S<U0>.foo<U1>(p0)
                }
            }
            note: in this case, func foo must be static, if func foo is non-static member method, it will be
                    wrappered by lambda
    */
    std::unordered_map<const GenericType*, Type*> originalTypeToNewType;
    auto genericTypes = CreateGenericTypeParamForAutoEnvImplDef(func, builder);
    auto classDef = CreateAutoEnvImplDef(
        className, genericTypes, func, superClassDef, originalTypeToNewType);
    CreateGenericOverrideMethodInAutoEnvImplDef(*classDef, func, originalTypeToNewType);
    CreateInstOverrideMethodInAutoEnvImplDef(*classDef, func, originalTypeToNewType);

    // cache class def
    autoEnvImplDefs.emplace(className, classDef);

    return classDef;
}

Function* ClosureConversion::LiftLambdaToGlobalFunc(
    ClassDef& autoEnvImplDef, Lambda& nestedFunc, const std::vector<GenericType*>& genericTypeParams,
    const std::unordered_map<const GenericType*, Type*>& instMap, const std::vector<Value*>& capturedValues)
{
    // ======================= Generate the global func declaration ======================= //
    // 1. create the global func identifier
    auto globalFuncIdentifier = GenerateGlobalFuncIdentifier(nestedFunc);
    auto srcCodeIdentifier = nestedFunc.GetSrcCodeIdentifier();

    // 2. create new func type
    auto newFuncParamTypes = nestedFunc.GetFuncType()->GetParamTypes();
    auto classRefTy = builder.GetType<RefType>(autoEnvImplDef.GetType());
    newFuncParamTypes.insert(newFuncParamTypes.begin(), classRefTy);
    auto newFuncRetType = nestedFunc.GetFuncType()->GetReturnType();
    auto newFuncTy = builder.GetType<FuncType>(newFuncParamTypes, newFuncRetType);
    newFuncTy = StaticCast<FuncType*>(ReplaceRawGenericArgType(*newFuncTy, instMap, builder));

    // 3. other info
    auto loc = nestedFunc.GetDebugLocation();
    std::vector<GenericType*> convertedGenericTypeParams;
    for (auto ty : genericTypeParams) {
        convertedGenericTypeParams.emplace_back(
            StaticCast<GenericType*>(ReplaceRawGenericArgType(*ty, instMap, builder)));
    }

    // 4. create global function declare
    auto globalFunc = builder.CreateFunction(newFuncTy, globalFuncIdentifier, srcCodeIdentifier, "",
        nestedFunc.GetTopLevelFunc()->GetPackageName(), convertedGenericTypeParams);
    globalFunc->SetDebugLocation(loc);
    SetLiftedLambdaAttr(*globalFunc, nestedFunc);
    auto sigInfo = FuncSigInfo{
        .funcName = nestedFunc.GetSrcCodeIdentifier(),
        .funcType = nestedFunc.GetFuncType(),
        .genericTypeParams = nestedFunc.GetGenericTypeParams()
    };
    globalFunc->SetOriginalLambdaInfo(sigInfo);

    // Specially, the lifted lambda should inherit local var ID
    globalFunc->InheritIDFromFunc(*nestedFunc.GetBody()->GetTopLevelFunc());
    // Specially, record the `env` value
    auto thisPtr = builder.CreateParameter(classRefTy, INVALID_LOCATION, *globalFunc);
    thisPtr->SetSrcCodeIdentifier("$env");
    for (auto param : nestedFunc.GetParams()) {
        globalFunc->AddParam(*param);
    }

    // ======================= Generate the global func body ======================= //
    ReplaceThisTypeInApplyAndInvoke(nestedFunc, convertedGenericTypeParams, builder);
    globalFunc->InitBody(*nestedFunc.GetBody());
    globalFunc->SetReturnValue(*nestedFunc.GetReturnValue());

    // Then we need to insert:
    // 1) expressions to help with the debug
    // if there is no captured vars in lambda, we don't generate Debug for env, then in cjdb
    // it will look like this: `func lambda(param1, param2, ...)`
    // not like this: `func lambda($CapturedVars, param1, param2, ...)`
    // it just looks like fine, there won't be bug if generate Debug
    Expression* envParamDebug = nullptr;
    if (autoEnvImplDef.GetAllInstanceVarNum() != 0) {
        envParamDebug =
            builder.CreateExpression<Debug>(builder.GetUnitTy(), thisPtr, "$env", globalFunc->GetEntryBlock());
        globalFunc->GetEntryBlock()->InsertExprIntoHead(*envParamDebug);
    }

    // Finally we should：
    // 1) convert all the usage of captured variable to fields in env
    ReplaceEnvVarWithMemberVar(capturedValues, envParamDebug, *globalFunc, *thisPtr, builder);

    // 2) keep relations between default's param's desugar func and the Parameter it belongs to.
    SetLiftedParamDftValHostParam(*globalFunc, nestedFunc);

    // 3) Traverse and instantiate the original generics with the new generics of lifted func
    auto thisTyReplacement = nestedFunc.GetTopLevelFunc()->GetParentCustomTypeOrExtendedType();
    GenericTypeConvertor gConvertor(instMap, builder);
    ConvertTypeFunc convertFunc = [&gConvertor, &thisTyReplacement, this](Type& type) {
        if (thisTyReplacement != nullptr) {
            auto res = ReplaceThisTypeToConcreteType(type, *thisTyReplacement, builder);
            if (res != &type) {
                return res;
            }
        }
        return gConvertor.ConvertToInstantiatedType(type);
    };
    PrivateTypeConverterNoInvokeOriginal converter(convertFunc, builder);
    auto preVisit = [&converter](Expression& e) {
        converter.VisitExpr(e);
        return VisitResult::CONTINUE;
    };
    Visitor::Visit(*globalFunc, preVisit);
    for (auto& param : globalFunc->GetParams()) {
        converter.VisitValue(*param);
    }

    convertedCache.emplace(&nestedFunc, globalFunc);
    return globalFunc;
}

ClassDef* ClosureConversion::GetOrCreateAutoEnvImplDef(
    Lambda& func, ClassDef& superClassDef, const std::vector<Value*>& boxedEnvs)
{
    auto it = duplicateLambdaName.find(func.GetIdentifier());
    CJC_ASSERT(it != duplicateLambdaName.end());
    auto className = CHIRMangling::ClosureConversion::GenerateLambdaImplClassMangleName(func, it->second);

    CJC_ASSERT(autoEnvImplDefs.count(className) == 0);

    /*
    1. if lambda is nothing to do with generic type, like: func foo(a: Int32): Bool, and there are captured
        variable in lambda body, assume they are `let a: Int32` and `var b: Int64`, then class def is like:
        class $Capture_Int64 {
            var value: Int64
        }
        class $Auto_Env_fooMangleName <: $Auto_Env_Base_param_1<Int32, Bool> {
            var a: Int32
            var b: Class-$Capture_Int64
            public override func fooMangleName(p0: Int32): Bool { // srcCodeIdentifier: $VirtualFuncInCC
                lambda's body
            }
        }
        note: member var `a` in $Auto_Env will be set value in member func `$VirtualFuncInCC`, so it's
                a mutable var not a readonly var

    2. if lambda is related with generic type, then collect all visiable generic types as class def's
    generic type params. specially, if lambda is like: foo<T>(a: Int32): Bool, there is generic type
    declared in lambda, class def is like:
        class $Auto_Env_fooMangleName<U> <: $Auto_Env_Base_param_1<Int32, Bool> {
            public override func fooMangleName(p0: Int32): Bool { // srcCodeIdentifier: $VirtualFuncInCC
                lambda's body
            }
        }
        note: replace generic type `T` in lambda body with `U`
    */
    std::unordered_map<const GenericType*, Type*> originalTypeToNewType;
    auto genericTypes = CreateGenericTypeParamForAutoEnvImplDef(*func.GetResult(), builder);
    auto classDef = CreateAutoEnvImplDef(
        className, genericTypes, *func.GetResult(), superClassDef, originalTypeToNewType);
    CreateMemberVarInAutoEnvImplDef(*classDef, boxedEnvs, originalTypeToNewType);

    auto parentFunc = func.GetTopLevelFunc();
    CJC_NULLPTR_CHECK(parentFunc);
    auto globalFunc = LiftLambdaToGlobalFunc(*classDef, func, genericTypes, originalTypeToNewType, boxedEnvs);
    if (srcCodeImportedFuncs.find(parentFunc) != srcCodeImportedFuncs.end()) {
        uselessClasses.emplace(classDef);
        uselessLambda.emplace(globalFunc);
    }
    CreateGenericOverrideMethodInAutoEnvImplDef(*classDef, *globalFunc, originalTypeToNewType);
    CreateInstOverrideMethodInAutoEnvImplDef(*classDef, *globalFunc, originalTypeToNewType);

    autoEnvImplDefs.emplace(className, classDef);
    return classDef;
}

void ClosureConversion::ReplaceUserPoint(Function& srcFunc, Expression& user, ClassDef& autoEnvImplDef)
{
    auto curBlock = user.GetParentBlock();
    auto autoEnvImplType = StaticCast<ClassType*>(autoEnvImplDef.GetType());
    std::vector<Value*> emptyEnvs;
    auto autoEnvObj = CreateAutoEnvImplObject(*curBlock, *autoEnvImplType, emptyEnvs, user, srcFunc);

    // typecast to base type; keep AutoEnv modal on the parent ClassType as well
    auto curClassTy = StaticCast<ClassType*>(StaticCast<RefType*>(autoEnvObj->GetType())->GetBaseType());
    auto superClassTy = curClassTy->GetSuperClassTy(&builder);
    CJC_NULLPTR_CHECK(superClassTy);
    superClassTy = StaticCast<ClassType*>(builder.WithModal(superClassTy, curClassTy->GetModalInfo()));
    auto superClassRefTy = builder.GetType<RefType>(superClassTy);
    auto castToBaseType = builder.CreateExpression<ClassStaticCast>(superClassRefTy, autoEnvObj, user.GetParentBlock());
    castToBaseType->MoveBefore(&user);

    auto res = CastTypeFromAutoEnvRefToFuncType(
        *srcFunc.GetFuncType(), *castToBaseType->GetResult(), user, GetOutDefDeclaredTypes(srcFunc), builder);
    user.ReplaceOperand(&srcFunc, res);
}

void ClosureConversion::ReplaceUserPoint(
    Lambda& srcFunc, Expression& user, const std::vector<Value*>& envs, ClassDef& autoEnvImplDef)
{
    auto curBlock = user.GetParentBlock();
    auto autoEnvImplType = StaticCast<ClassType*>(autoEnvImplDef.GetType());
    Value* autoEnvObj = nullptr;
    // if user is in lambda func body, then `autoEnvObj` is `this`
    auto it = convertedCache.find(&srcFunc);
    CJC_ASSERT(it != convertedCache.end());
    auto globalFunc = it->second;
    Type* thisTy = nullptr;
    if (user.GetTopLevelFunc() == globalFunc) {
        // maybe we should call itself, not method in AutoEnvObj
        autoEnvObj = user.GetTopLevelFunc()->GetParam(0);
        thisTy = builder.GetType<RefType>(InstantiateAutoEnvGenericBaseType(
            *StaticCast<ClassType*>(autoEnvObj->GetType()->StripAllRefs()), user, builder));
    } else {
        autoEnvObj = CreateAutoEnvImplObject(*curBlock, *autoEnvImplType, envs, user, *srcFunc.GetResult());
        thisTy = autoEnvObj->GetType();
    }
    if (auto apply = DynamicCast<ApplyBase*>(&user); apply && apply->GetCallee() == srcFunc.GetResult()) {
        auto methods = autoEnvImplDef.GetMethods();
        auto newCallee = methods.back();
        auto newArgs = apply->GetArgs();
        newArgs.insert(newArgs.begin(), autoEnvObj);
        auto retType = apply->GetResult()->GetType();
        auto loc = apply->GetDebugLocation();
        auto callCtx = FuncCallContext{
            .args = newArgs,
            .thisType = thisTy};

        Expression* newApply = nullptr;
        if (apply->IsTerminator()) {
            auto& awe = StaticCast<TryApply&>(*apply);
            newApply = builder.CreateExpression<TryApply>(
                loc, retType, newCallee, callCtx, awe.GetSuccessBlock(), awe.GetErrorBlock(), user.GetParentBlock());
        } else {
            newApply = builder.CreateExpression<Apply>(loc, retType, newCallee, callCtx, user.GetParentBlock());
        }
        apply->ReplaceWith(*newApply);
    } else {
        auto res = CastTypeFromAutoEnvRefToFuncType(*StaticCast<FuncType*>(srcFunc.GetResult()->GetType()),
            *autoEnvObj, user, GetOutDefDeclaredTypesInClosure(*srcFunc.GetResult()), builder);
        user.ReplaceOperand(srcFunc.GetResult(), res);
    }
}

ClassDef* ClosureConversion::GetOrCreateInstAutoEnvBaseDef(const FuncType& funcType, ClassDef& superClass)
{
    auto className = CHIRMangling::ClosureConversion::GenerateInstantiatedBaseClassMangleName(funcType);
    auto it = instAutoEnvBaseDefs.find(className);
    if (it != instAutoEnvBaseDefs.end()) {
        return it->second;
    }

    // create class def
    auto classDef = builder.CreateClass(INVALID_LOCATION, "", className, package.GetName(), true, false);
    std::vector<Type*> emptyTypeArgs;
    auto classTy = builder.GetType<ClassType>(classDef, emptyTypeArgs);
    classDef->SetType(*classTy);

    // set super class type
    std::vector<Type*> typeArgs;
    for (auto& ty : funcType.GetTypeArgs()) {
        typeArgs.emplace_back(ty->GetDataType(builder));
    }
    auto superClassTy = builder.GetType<ClassType>(&superClass, typeArgs);
    classDef->SetSuperClassTy(*superClassTy);

    // set attribute
    SetAutoEnvBaseDefAttr(*classDef);

    // add abstract method
    CreateVirtualFuncInAutoEnvBaseDef(*classDef, INST_VIRTUAL_FUNC, funcType.GetTypeArgs(), builder);

    // cache class def
    instAutoEnvBaseDefs.emplace(className, classDef);

    return classDef;
}

void ClosureConversion::ConvertGlobalFunctions()
{
    Utils::ProfileRecorder recorder("ClosureConversion", "ConvertGlobalFunctions");
    for (auto func : package.GetGlobalFunctions()) {
        if (func->IsCFunc()) {
            continue; // never lift CFunc
        }
        auto users = func->GetUsers();
        bool convertFlag{false};
        for (auto user : users) {
            if (IsCalleeOfApply(*user, *func)) {
                continue;
            }
            auto autoEnvBaseDef = GetOrCreateAutoEnvBaseDef(*func->GetFuncType());
            auto autoEnvImplDef = GetOrCreateAutoEnvImplDef(*func, *autoEnvBaseDef);
            ReplaceUserPoint(*func, *user, *autoEnvImplDef);
            convertFlag = true;
            if (opts.chirDebugOptimizer) {
                PrintGlobalFuncInfo(func->GetDebugLocation().GetBeginPos());
            }
        }
        if (opts.enIncrementalCompilation && convertFlag) {
            if (!func->GetRawMangledName().empty()) {
                ccOutFuncsRawMangle.emplace(func->GetRawMangledName());
            }
        }
        RemoveGetInstantiateValue(users);
    }
}

void ClosureConversion::ConvertApplyToInvoke(ApplyBase& apply)
{
    auto callee = apply.GetCallee();
    ClassDef* autoEnvBaseDef = nullptr;
    ClassType* instParentType = nullptr;
    if (auto funcType = DynamicCast<FuncType*>(callee->GetType())) {
        // callee is still func type; keep FuncType modal on AutoEnv ClassType, not in ClassDef name
        auto modal = funcType->GetModalInfo();
        auto& dataFuncType = *StaticCast<FuncType*>(funcType->GetDataType(builder));
        autoEnvBaseDef = GetOrCreateAutoEnvBaseDef(dataFuncType);
        instParentType = InstantiateAutoEnvBaseType(*autoEnvBaseDef, dataFuncType, builder);
        instParentType = InstantiateAutoEnvGenericBaseType(*instParentType, apply, builder);
        instParentType = StaticCast<ClassType*>(builder.WithModal(instParentType, modal));
    } else {
        // callee has been replaced in closure conversion, then apply must be converted to invoke
        instParentType = StaticCast<ClassType*>(StaticCast<RefType*>(callee->GetType())->GetBaseType());
        autoEnvBaseDef = instParentType->GetClassDef();
    }
    auto [methodName, originalFuncType] = GetFuncTypeFromAutoEnvBaseDef(*autoEnvBaseDef);
    auto methods = autoEnvBaseDef->GetMethods();
    CJC_ASSERT(methods.size() == 1);
    auto invokeInfo = InvokeCallContext {
        .method = methods[0],
        .caller = callee,
        .funcCallCtx = FuncCallContext {
            .args = apply.GetArgs(),
            .thisType = instParentType
        }
    };
    Expression* invoke = nullptr;
    if (apply.IsTerminator()) {
        auto& applyE = StaticCast<TryApply&>(apply);
        invoke = builder.CreateExpression<TryInvoke>(
            applyE.GetDebugLocation(), applyE.GetResult()->GetType(), invokeInfo,
            applyE.GetSuccessBlock(), applyE.GetErrorBlock(), applyE.GetParentBlock());
    } else {
        invoke = builder.CreateExpression<Invoke>(
            apply.GetDebugLocation(), apply.GetResult()->GetType(), invokeInfo, apply.GetParentBlock());
    }
    invoke->Set<VirMethodOffset>(0);
    apply.ReplaceWith(*invoke);
}

void ClosureConversion::ConvertExpressions()
{
    Utils::ProfileRecorder recorder("ClosureConversion", "ConvertExpressions");
    auto preVisit = [this](Expression& e) {
        if (auto apply = DynamicCast<ApplyBase*>(&e); apply && ApplyNeedConvertToInvoke(*apply)) {
            ConvertApplyToInvoke(*apply);
        } else if (TypeCastNeedConvertToBox(e)) {
            auto& cast = StaticCast<TypeCast&>(e);
            auto box = builder.CreateExpression<Box>(
                cast.GetResult()->GetType(), cast.GetSourceValue(), cast.GetParentBlock());
            cast.ReplaceWith(*box);
        } else if (TypeCastNeedConvertToUnBox(e)) {
            auto& cast = StaticCast<TypeCast&>(e);
            auto unbox = builder.CreateExpression<UnBoxToValue>(
                cast.GetResult()->GetType(), cast.GetSourceValue(), cast.GetParentBlock());
            cast.ReplaceWith(*unbox);
        } else if (BoxNeedConvertToTypeCast(e)) {
            auto& box = StaticCast<Box&>(e);
            auto typecast = builder.CreateExpression<ClassStaticCast>(
                box.GetResult()->GetType(), box.GetSourceValue(), box.GetParentBlock());
            box.ReplaceWith(*typecast);
        } else if (UnBoxNeedConvertToTypeCast(e)) {
            auto& unbox = StaticCast<UnBoxToValue&>(e);
            auto typecast = builder.CreateExpression<ClassStaticCast>(
                unbox.GetResult()->GetType(), unbox.GetSourceValue(), unbox.GetParentBlock());
            unbox.ReplaceWith(*typecast);
        }
        return VisitResult::CONTINUE;
    };
    for (auto func : package.GetGlobalFuncsWithBody()) {
        if (func->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        Visitor::Visit(*func, preVisit);
    }
}

void ClosureConversion::CreateVTableForAutoEnvDef()
{
    Utils::ProfileRecorder recorder("ClosureConversion", "CreateVTableForAutoEnvDef");
    auto insertDef =
        [](const std::unordered_map<std::string, ClassDef*>& candidateDefs, std::vector<CustomTypeDef*>& targetDefs) {
            for (const auto& it : candidateDefs) {
                targetDefs.emplace_back(it.second);
            }
        };
    std::vector<CustomTypeDef*> defs;
    insertDef(genericAutoEnvBaseDefs, defs);
    insertDef(instAutoEnvBaseDefs, defs);
    insertDef(instAutoEnvWrapperDefs, defs);
    insertDef(autoEnvImplDefs, defs);

    auto generator = GenerateVTable(package, defs, builder, opts, "CreateVTableForAutoEnvDef");
    generator.CreateVTable();
    generator.SetSrcFuncType();
}

ClassDef* ClosureConversion::CreateAutoEnvWrapper(const std::string& className, ClassType& superClassType)
{
    auto wrapperClassDef = builder.CreateClass(INVALID_LOCATION, "", className, package.GetName(), true, false);
    std::vector<Type*> emptyTypeArgs;
    auto classType = builder.GetType<ClassType>(wrapperClassDef, emptyTypeArgs);
    wrapperClassDef->SetType(*classType);

    wrapperClassDef->SetSuperClassTy(superClassType);

    SetAutoEnvImplDefAttr(*wrapperClassDef);

    return wrapperClassDef;
}

void ClosureConversion::CreateMemberVarInAutoEnvWrapper(ClassDef& autoEnvWrapperDef)
{
    Type* memberVarType = autoEnvWrapperDef.GetSuperClassTy()->GetSuperClassTy(&builder);
    memberVarType = builder.GetType<RefType>(memberVarType);

    AttributeInfo attributeInfo;
    attributeInfo.SetAttr(Attribute::PUBLIC, true);

    auto memberVar = MemberVarInfo {
        .name = "v",
        .type = memberVarType,
        .attributeInfo = attributeInfo,
        .loc = INVALID_LOCATION,
        .outerDef = &autoEnvWrapperDef
    };
    autoEnvWrapperDef.AddInstanceVar(memberVar);
}

Function* ClosureConversion::CreateGenericMethodInAutoEnvWrapper(ClassDef& autoEnvWrapperDef)
{
    // 1. create function type
    auto instFuncTypeArgs = GetInstFuncTypeArgsOfAutoEnvWrapper(autoEnvWrapperDef, builder);
    std::unordered_map<const GenericType*, Type*> emptyTable;
    auto [paramTypes, retType] = CreateFuncTypeWithBoxType(
        autoEnvWrapperDef, instFuncTypeArgs, emptyTable, builder);
    auto autoEnvWrapperRefType = builder.GetType<RefType>(autoEnvWrapperDef.GetType());
    paramTypes.insert(paramTypes.begin(), autoEnvWrapperRefType);
    auto funcType = builder.GetType<FuncType>(paramTypes, retType);

    // 2. create function
    auto funcMangledName =
        CHIRMangling::ClosureConversion::GenerateWrapperClassGenericOverrideFuncMangleName(autoEnvWrapperDef);
    auto func = builder.CreateFunction(funcType, funcMangledName, GENERIC_VIRTUAL_FUNC, "", package.GetName());
    autoEnvWrapperDef.AddMethod(func);

    // 3. set attribute
    SetMemberMethodAttr(*func, false);

    // 4. create function body
    auto blockGroup = builder.CreateBlockGroup(*func);
    func->InitBody(*blockGroup);
    auto entry = builder.CreateBlock(blockGroup);
    blockGroup->SetEntryBlock(entry);

    // 5. create parameters
    for (auto paramTy : paramTypes) {
        builder.CreateParameter(paramTy, INVALID_LOCATION, *func);
    }

    // 6. create return value
    auto retRefTy = builder.GetType<RefType>(retType);
    auto retVal = CreateAndAppendExpression<Allocate>(builder, retRefTy, retType, entry);
    func->SetReturnValue(*retVal->GetResult());

    // 7. create invoke
    auto memberVars = autoEnvWrapperDef.GetDirectInstanceVars();
    CJC_ASSERT(memberVars.size() == 1);
    auto memberVarType = StaticCast<ClassType*>(memberVars[0].type->StripAllRefs());
    auto instCustomType = memberVarType;
    auto [methodName, originalFuncType] = GetFuncTypeFromAutoEnvBaseDef(*instCustomType->GetClassDef());
    auto methods = instCustomType->GetClassDef()->GetMethods();
    CJC_ASSERT(methods.size() == 1);

    auto& funcParams = func->GetParams();
    std::vector<Value*> invokeArgs(funcParams.begin() + 1, funcParams.end());

    auto memberVarRefType = builder.GetType<RefType>(memberVarType);
    auto memberVarRefRefType = builder.GetType<RefType>(memberVarRefType);
    auto memberVarRefRef = CreateAndAppendExpression<GetElementRef>(
        builder, memberVarRefRefType, funcParams[0], std::vector<uint64_t>{0}, entry)->GetResult();
    auto memberVarRef = CreateAndAppendExpression<Load>(builder, memberVarRefType, memberVarRefRef, entry)->GetResult();

    auto invokeInfo = InvokeCallContext {
        .method = methods[0],
        .caller = memberVarRef,
        .funcCallCtx = FuncCallContext {
            .args = invokeArgs,
            .thisType = instCustomType
        }
    };
    auto invokeRes = CreateAndAppendExpression<Invoke>(builder, retType, invokeInfo, entry)->GetResult();
    invokeRes->GetExpr()->Set<VirMethodOffset>(0);

    // 8. store return value and exit
    CreateAndAppendExpression<Store>(builder, builder.GetType<UnitType>(), invokeRes, retVal->GetResult(), entry);
    CreateAndAppendTerminator<Exit>(builder, entry);

    return func;
}

void ClosureConversion::CreateInstMethodInAutoEnvWrapper(ClassDef& autoEnvWrapperDef, Function& genericFunc)
{
    // 1. create function type
    auto superDef = autoEnvWrapperDef.GetSuperClassDef();
    CJC_ASSERT(superDef->GetType()->IsAutoEnvInstBase());
    auto methods = superDef->GetMethods();
    CJC_ASSERT(methods.size() == 1);
    auto parentFuncType = methods[0]->GetFuncType();
    auto paramTypes = parentFuncType->GetParamTypes();
    CJC_ASSERT(!paramTypes.empty());
    auto autoEnvWrapperRefType = builder.GetType<RefType>(autoEnvWrapperDef.GetType());
    paramTypes[0] = autoEnvWrapperRefType;
    auto retType = parentFuncType->GetReturnType();
    auto funcType = builder.GetType<FuncType>(paramTypes, retType);

    // 2. create function
    auto funcNamePrefix = autoEnvWrapperDef.GetIdentifierWithoutPrefix();
    auto funcMangledName =
        CHIRMangling::ClosureConversion::GenerateWrapperClassInstOverrideFuncMangleName(autoEnvWrapperDef);
    auto func = builder.CreateFunction(funcType, funcMangledName, INST_VIRTUAL_FUNC, "", package.GetName());
    autoEnvWrapperDef.AddMethod(func);

    // 3. set attribute
    SetMemberMethodAttr(*func, false);

    // 4. create function body
    auto blockGroup = builder.CreateBlockGroup(*func);
    func->InitBody(*blockGroup);
    auto entry = builder.CreateBlock(blockGroup);
    blockGroup->SetEntryBlock(entry);

    // 5. create parameters
    for (auto paramTy : paramTypes) {
        builder.CreateParameter(paramTy, INVALID_LOCATION, *func);
    }

    // 6. create return value
    auto retRefTy = builder.GetType<RefType>(retType);
    auto retVal = CreateAndAppendExpression<Allocate>(builder, retRefTy, retType, entry);
    func->SetReturnValue(*retVal->GetResult());

    auto& params = func->GetParams();
    auto context = FuncCallContext {
        .args = std::vector<Value*>(params.begin(), params.end()),
        .thisType = autoEnvWrapperDef.GetType()
    };
    auto apply = CreateAndAppendExpression<Apply>(builder, retType, &genericFunc, context, entry);

    CreateAndAppendExpression<Store>(
        builder, builder.GetType<UnitType>(), apply->GetResult(), retVal->GetResult(), entry);
    CreateAndAppendTerminator<Exit>(builder, entry);

    // 7. create wrapper class if type is mismatched
    CastApplyArgAndRetIfNeed(*apply);
}

ClassDef* ClosureConversion::GetOrCreateAutoEnvWrapper(ClassType& instAutoEnvBaseType)
{
    auto instAutoEnvBaseDef = instAutoEnvBaseType.GetClassDef();
    auto wrapperName = CHIRMangling::ClosureConversion::GenerateWrapperClassMangleName(*instAutoEnvBaseDef);
    auto it = instAutoEnvWrapperDefs.find(wrapperName);
    if (it != instAutoEnvWrapperDefs.end()) {
        return it->second;
    }

    auto wrapperClassDef = CreateAutoEnvWrapper(wrapperName, instAutoEnvBaseType);
    CreateMemberVarInAutoEnvWrapper(*wrapperClassDef);
    auto genericFunc = CreateGenericMethodInAutoEnvWrapper(*wrapperClassDef);
    CreateInstMethodInAutoEnvWrapper(*wrapperClassDef, *genericFunc);

    instAutoEnvWrapperDefs.emplace(wrapperName, wrapperClassDef);
    return wrapperClassDef;
}

void ClosureConversion::CastApplyArgAndRetIfNeed(ApplyBase& e)
{
    auto calleeType = StaticCast<FuncType*>(e.GetCallee()->GetType());
    if (!calleeType->IsCJFunc()) {
        return;
    }
    // 1. cast args
    /** func foo<T>(a: ()->T): Int32 {
     *      return true
     *  }
     *  func goo(): Bool {
     *      return true
     *  }
     *  var x: Int32 = foo<Bool>(goo)
     *  closure type of `()->T` is Class-$AutoEnvGenericBase, closure type of `()->Bool` is Class-$AutoEnvInstBase
     *  Class-$AutoEnvGenericBase is parent type of Class-$AutoEnvInstBase
     *  we can cast type from sub type to parent type
     */
    auto args = e.GetArgs();
    auto paramTypes = calleeType->GetParamTypes();
    auto index = OperandNeedTypeCast(args, paramTypes, 1);
    if (!index.empty()) {
        AddTypeCastForOperand({&e, index}, builder);
    }
     // 2. cast ret
     /** func foo<T>(a: ()->T): ()->T {
     *      return a
     *  }
     *  func goo(): Bool {
     *      return true
     *  }
     *  var x: ()->Bool = foo<Bool>(goo)
     *  return type of func foo is `()->T`, but x's type is ()->Bool
     *  closure type of `()->T` is Class-$AutoEnvGenericBase, closure type of `()->Bool` is Class-$AutoEnvInstBase
     *  Class-$AutoEnvGenericBase is parent type of Class-$AutoEnvInstBase
     *  we can't cast type from parent type to sub type, a wrapper class is needed
     */
    auto declaredRetType = calleeType->GetReturnType()->StripAllRefs();
    auto applyRetType = e.GetResult()->GetType()->StripAllRefs();
    if (!declaredRetType->IsAutoEnvInstBase() && applyRetType->IsAutoEnvInstBase()) {
        WrapApplyRetVal(e);
    }
}

void ClosureConversion::WrapApplyRetVal(ApplyBase& apply)
{
    /**
     *  Apply:
     *  convert from:
     *  %0: $AutoEnvInstBase& = Apply(xxx)
     *  %1: xxx = Expression(%0)
     *
     *  to:
     *  %0: $AutoEnvGenericBase& = Apply(xxx)
     *  %2: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %3: Unit = StoreElementRef(%0, %2, 0)
     *  %4: $AutoEnvInstBase& = TypeCast(%2)
     *  %1: xxx = Expression(%4)
     *
     *  TryApply:
     *  convert from:
     *  Block #0:
     *  %0: $AutoEnvInstBase& = TryApply(xxx, #1, #2)
     *  Block #1:
     *  %1: xxx = Expression(%0)
     *  Block #2:
     *  %2: xxx = Expression(%0)
     *
     *  to:
     *  Block #0:
     *  %0: $AutoEnvGenericBase& = TryApply(xxx, #1, #2)
     *  Block #1:
     *  %3: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %4: Unit = StoreElementRef(%0, %3, 0)
     *  %5: $AutoEnvInstBase& = TypeCast(%3)
     *  %1: xxx = Expression(%5)
     *  Block #2:
     *  %6: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %7: Unit = StoreElementRef(%0, %6, 0)
     *  %8: $AutoEnvInstBase& = TypeCast(%6)
     *  %2: xxx = Expression(%8)
     */
    // 1. create $Auto_Env_wrapper
    auto applyRetVal = apply.GetResult();
    auto applyRetType = applyRetVal->GetType();
    auto applyRetTypeNoRef = StaticCast<ClassType*>(applyRetType->StripAllRefs());
    auto srcModal = applyRetTypeNoRef->GetModalInfo();
    auto autoEnvWrapperDef = GetOrCreateAutoEnvWrapper(*applyRetTypeNoRef);

    // 2. convert return type (keep the source AutoEnv modal on the GenericBase view)
    auto newApplyRetType = builder.WithModal(
        builder.GetType<RefType>(autoEnvWrapperDef->GetSuperClassDef()->GetSuperClassTy()), srcModal);
    ConvertTypeFunc convertRetType = [&applyRetType, &newApplyRetType](const Type& type) {
        CJC_ASSERT(&type == applyRetType);
        return newApplyRetType;
    };
    PrivateTypeConverter converter(convertRetType, builder);
    converter.VisitValue(*applyRetVal);

    auto wrapperTys = GetModalAwareAutoEnvWrapperTypes(builder, *autoEnvWrapperDef, *applyRetTypeNoRef);
    auto* autoEnvWrapperType = wrapperTys.first;
    auto* autoEnvWrapperRefType = wrapperTys.second;
    // ClassStaticCast target must also carry the same modal as the allocated wrapper.
    applyRetType = builder.WithModal(applyRetType, srcModal);
    if (apply.IsTerminator()) {
        // TryApply is a terminator, insert wrapper before each user
        for (auto user : applyRetVal->GetUsers()) {
            if (user->GetExprKind() == ExprKind::INSTANCEOF) {
                continue;
            }
            // 3. create $Auto_Env_wrapper object
            auto userParentBlock = user->GetParentBlock();
            auto allocate =
                builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, userParentBlock);
            allocate->MoveBefore(user);

            auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
                builder.GetUnitTy(), applyRetVal, allocate->GetResult(), std::vector<uint64_t>{0}, userParentBlock);
            storeMemberVar->MoveAfter(allocate);

            // typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
            auto typecast =
                builder.CreateExpression<ClassStaticCast>(applyRetType, allocate->GetResult(), userParentBlock);
            typecast->MoveAfter(storeMemberVar);

            // 4. replace user
            user->ReplaceOperand(applyRetVal, typecast->GetResult());
        }
    } else {
        // 3. create $Auto_Env_wrapper object
        auto parentBlock = apply.GetParentBlock();
        auto allocate = builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, parentBlock);
        allocate->MoveAfter(&apply);

        auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
            builder.GetUnitTy(), applyRetVal, allocate->GetResult(), std::vector<uint64_t>{0}, parentBlock);
        storeMemberVar->MoveAfter(allocate);

        // typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
        auto typecast = builder.CreateExpression<ClassStaticCast>(applyRetType, allocate->GetResult(), parentBlock);
        typecast->MoveAfter(storeMemberVar);

        // 4. replace user
        ReplaceOperandWithAutoEnvWrapperClass(*applyRetVal, *typecast->GetResult(), {storeMemberVar});
    }
}

void ClosureConversion::CastInvokeRetIfNeed(DynamicDispatch& e)
{
    // same reason with Apply
    auto declaredRetType = e.GetMethodType()->GetReturnType()->StripAllRefs();
    auto invokeRetType = e.GetResult()->GetType()->StripAllRefs();
    if (!declaredRetType->IsAutoEnvInstBase() && invokeRetType->IsAutoEnvInstBase()) {
        WrapInvokeRetVal(e);
    }
}

void ClosureConversion::WrapInvokeRetVal(DynamicDispatch& e)
{
    /**
     *  Invoke:
     *  convert from:
     *  %0: $AutoEnvInstBase& = Invoke(xxx)
     *  %1: xxx = Expression(%0)
     *
     *  to:
     *  %0: $AutoEnvGenericBase& = Invoke(xxx)
     *  %2: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %3: Unit = StoreElementRef(%0, %2, 0)
     *  %4: $AutoEnvInstBase& = TypeCast(%2)
     *  %1: xxx = Expression(%4)
     *
     *  TryInvoke:
     *  convert from:
     *  Block #0:
     *  %0: $AutoEnvInstBase& = TryInvoke(xxx, #1, #2)
     *  Block #1:
     *  %1: xxx = Expression(%0)
     *  Block #2:
     *  %2: xxx = Expression(%0)
     *
     *  to:
     *  Block #0:
     *  %0: $AutoEnvGenericBase& = TryInvoke(xxx, #1, #2)
     *  Block #1:
     *  %3: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %4: Unit = StoreElementRef(%0, %3, 0)
     *  %5: $AutoEnvInstBase& = TypeCast(%3)
     *  %1: xxx = Expression(%5)
     *  Block #2:
     *  %6: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %7: Unit = StoreElementRef(%0, %6, 0)
     *  %8: $AutoEnvInstBase& = TypeCast(%6)
     *  %2: xxx = Expression(%8)
     */
    // 1. create $Auto_Env_wrapper
    auto invokeRetVal = e.GetResult();
    auto invokeRetType = invokeRetVal->GetType();
    auto invokeRetTypeNoRef = StaticCast<ClassType*>(invokeRetType->StripAllRefs());
    auto srcModal = invokeRetTypeNoRef->GetModalInfo();
    auto autoEnvWrapperDef = GetOrCreateAutoEnvWrapper(*invokeRetTypeNoRef);

    // 2. convert return type
    CJC_NULLPTR_CHECK(autoEnvWrapperDef->GetSuperClassDef());
    auto newInvokeRetType = builder.WithModal(
        builder.GetType<RefType>(autoEnvWrapperDef->GetSuperClassDef()->GetSuperClassTy()), srcModal);
    ConvertTypeFunc convertRetType = [&invokeRetType, &newInvokeRetType](const Type& type) {
        CJC_ASSERT(&type == invokeRetType);
        return newInvokeRetType;
    };
    PrivateTypeConverter converter(convertRetType, builder);
    converter.VisitValue(*invokeRetVal);

    auto wrapperTys = GetModalAwareAutoEnvWrapperTypes(builder, *autoEnvWrapperDef, *invokeRetTypeNoRef);
    auto* autoEnvWrapperType = wrapperTys.first;
    auto* autoEnvWrapperRefType = wrapperTys.second;
    invokeRetType = builder.WithModal(invokeRetType, srcModal);
    if (e.IsTerminator()) {
        // TryInvoke is a terminator, insert wrapper before each user
        for (auto user : invokeRetVal->GetUsers()) {
            if (user->GetExprKind() == ExprKind::INSTANCEOF) {
                continue;
            }
            // 3. create $Auto_Env_wrapper object
            auto userParentBlock = user->GetParentBlock();
            auto allocate =
                builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, userParentBlock);
            allocate->MoveBefore(user);

            auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
                builder.GetUnitTy(), invokeRetVal, allocate->GetResult(), std::vector<uint64_t>{0}, userParentBlock);
            storeMemberVar->MoveAfter(allocate);

            // typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
            auto typecast =
                builder.CreateExpression<ClassStaticCast>(invokeRetType, allocate->GetResult(), userParentBlock);
            typecast->MoveAfter(storeMemberVar);

            // 4. replace user
            user->ReplaceOperand(invokeRetVal, typecast->GetResult());
        }
    } else {
        // 3. create $Auto_Env_wrapper object
        auto parentBlock = e.GetParentBlock();
        auto allocate = builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, parentBlock);
        allocate->MoveAfter(&e);

        auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
            builder.GetUnitTy(), invokeRetVal, allocate->GetResult(), std::vector<uint64_t>{0}, parentBlock);
        storeMemberVar->MoveAfter(allocate);

        // typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
        auto typecast = builder.CreateExpression<ClassStaticCast>(invokeRetType, allocate->GetResult(), parentBlock);
        typecast->MoveAfter(storeMemberVar);

        // 4. replace user
        ReplaceOperandWithAutoEnvWrapperClass(*invokeRetVal, *typecast->GetResult(), {storeMemberVar});
    }
}

void ClosureConversion::CastGetElementRefRetIfNeed(GetElementRef& e)
{
    auto getEleRefRetType = e.GetResult()->GetType()->StripAllRefs();
    // only Auto_Env_InstBase need wrapper
    if (!getEleRefRetType->IsAutoEnvInstBase()) {
        return;
    }
    /** class A<T> {
     *      var a: ()->T
     *  }
     *  var b: ()->Bool = A<Bool>().a
     *
     *  a's type is `()->T`, but b's type is ()->Bool
     *  closure type of `()->T` is Class-$AutoEnvGenericBase, closure type of `()->Bool` is Class-$AutoEnvInstBase
     *  Class-$AutoEnvGenericBase is parent type of Class-$AutoEnvInstBase
     *  we can't cast type from parent type to sub type, a wrapper class is needed
     */
    auto locationType = e.GetBase()->GetType();
    for (auto& idx : e.GetPath()) {
        locationType = GetFieldOfType(*locationType, idx, builder);
        CJC_NULLPTR_CHECK(locationType);
    }
    if (!locationType->StripAllRefs()->IsAutoEnvInstBase()) {
        WrapGetElementRefRetVal(e);
    }
}

void ClosureConversion::WrapGetElementRefRetVal(GetElementRef& getEleRef)
{
    /** convert from:
     *  %0: $AutoEnvInstBase&& = GetElementRef(xxx)
     *  %1: $AutoEnvInstBase& = Load(%0)
     *  %2: xxx = Expression(%1)
     *
     *  to:
     *  %0: $AutoEnvGenericBase&& = GetElementRef(xxx)
     *  %3: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %4: $AutoEnvGenericBase& = Load(%0)
     *  %5: Unit = StoreElementRef(%4, %3, 0)
     *  %6: $AutoEnvInstBase& = TypeCast(%3)
     *  %7: $AutoEnvInstBase&& = Allocate($AutoEnvInstBase&)
     *  %8: Unit = Store(%6, %7)
     *  %1: $AutoEnvInstBase& = Load(%7)
     *  %2: xxx = Expression(%1)
     */
    // 1. create $Auto_Env_wrapper
    auto getEleRefRetVal = getEleRef.GetResult();
    auto getEleRefRetType = getEleRefRetVal->GetType();
    const size_t refDim = 2;
    CJC_ASSERT(getEleRefRetType->IsReferenceTypeWithRefDims(refDim));
    auto getEleRefRetTypeNoRef = StaticCast<ClassType*>(getEleRefRetType->StripAllRefs());
    auto srcModal = getEleRefRetTypeNoRef->GetModalInfo();
    auto autoEnvWrapperDef = GetOrCreateAutoEnvWrapper(*getEleRefRetTypeNoRef);

    // 2. convert return type
    auto newGetEleRefRetType = builder.WithModal(
        builder.GetType<RefType>(builder.GetType<RefType>(autoEnvWrapperDef->GetSuperClassDef()->GetSuperClassTy())),
        srcModal);
    ConvertTypeFunc convertRetType = [&getEleRefRetType, &newGetEleRefRetType](const Type& type) {
        CJC_ASSERT(&type == getEleRefRetType);
        return newGetEleRefRetType;
    };
    PrivateTypeConverter converter(convertRetType, builder);
    converter.VisitValue(*getEleRefRetVal);

    // 3. create $Auto_Env_wrapper object
    auto parentBlock = getEleRef.GetParentBlock();
    auto wrapperTys = GetModalAwareAutoEnvWrapperTypes(builder, *autoEnvWrapperDef, *getEleRefRetTypeNoRef);
    auto* autoEnvWrapperType = wrapperTys.first;
    auto* autoEnvWrapperRefType = wrapperTys.second;
    auto allocate1 = builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, parentBlock);
    allocate1->MoveAfter(&getEleRef);

    auto loadRetType = StaticCast<RefType*>(newGetEleRefRetType)->GetBaseType();
    auto load = builder.CreateExpression<Load>(loadRetType, getEleRefRetVal, parentBlock);
    load->MoveAfter(allocate1);

    auto memberVar = load->GetResult();
    auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
        builder.GetUnitTy(), memberVar, allocate1->GetResult(), std::vector<uint64_t>{0}, parentBlock);
    storeMemberVar->MoveAfter(load);

    // typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
    // getEleRefRetType is still the pre-convert InstBase&&; cast target is InstBase& with modal.
    auto expectedType = builder.WithModal(StaticCast<RefType*>(getEleRefRetType)->GetBaseType(), srcModal);
    auto typecast = builder.CreateExpression<ClassStaticCast>(expectedType, allocate1->GetResult(), parentBlock);
    typecast->MoveAfter(storeMemberVar);

    auto typecastRetType = typecast->GetResult()->GetType();
    auto allocate2RetType = builder.GetType<RefType>(typecastRetType);
    auto allocate2 = builder.CreateExpression<Allocate>(allocate2RetType, typecastRetType, parentBlock);
    allocate2->MoveAfter(typecast);

    auto store = builder.CreateExpression<Store>(
        builder.GetUnitTy(), typecast->GetResult(), allocate2->GetResult(), parentBlock);
    store->MoveAfter(allocate2);

    // 4. replace user
    ReplaceOperandWithAutoEnvWrapperClass(*getEleRefRetVal, *allocate2->GetResult(), {load});
}

void ClosureConversion::WrapFieldRetVal(Field& field)
{
    /** convert from:
     *  %0: $AutoEnvInstBase& = Field(xxx)
     *  %1: xxx = Expression(%0)
     *
     *  to:
     *  %0: $AutoEnvGenericBase& = Field(xxx)
     *  %2: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %3: Unit = StoreElementRef(%0, %2, 0)
     *  %4: $AutoEnvInstBase& = TypeCast(%2)
     *  %1: xxx = Expression(%4)
     */
    // 1. create $Auto_Env_wrapper
    auto fieldRetVal = field.GetResult();
    auto fieldRetType = fieldRetVal->GetType();
    CJC_ASSERT(fieldRetType->IsReferenceTypeWithRefDims(1));
    auto fieldRetTypeNoRef = StaticCast<ClassType*>(fieldRetType->StripAllRefs());
    auto srcModal = fieldRetTypeNoRef->GetModalInfo();
    auto autoEnvWrapperDef = GetOrCreateAutoEnvWrapper(*fieldRetTypeNoRef);

    // 2. convert return type
    auto newfieldRetType = builder.WithModal(
        builder.GetType<RefType>(autoEnvWrapperDef->GetSuperClassDef()->GetSuperClassTy()), srcModal);
    ConvertTypeFunc convertRetType = [&fieldRetType, &newfieldRetType](const Type& type) {
        CJC_ASSERT(&type == fieldRetType);
        return newfieldRetType;
    };
    PrivateTypeConverter converter(convertRetType, builder);
    converter.VisitValue(*fieldRetVal);

    // 3. create $Auto_Env_wrapper object
    auto parentBlock = field.GetParentBlock();
    auto wrapperTys = GetModalAwareAutoEnvWrapperTypes(builder, *autoEnvWrapperDef, *fieldRetTypeNoRef);
    auto* autoEnvWrapperType = wrapperTys.first;
    auto* autoEnvWrapperRefType = wrapperTys.second;
    auto allocate = builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, parentBlock);
    allocate->MoveAfter(&field);

    auto memberVar = fieldRetVal;
    auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
        builder.GetUnitTy(), memberVar, allocate->GetResult(), std::vector<uint64_t>{0}, parentBlock);
    storeMemberVar->MoveAfter(allocate);

    // typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
    fieldRetType = builder.WithModal(fieldRetType, srcModal);
    auto typecast = builder.CreateExpression<ClassStaticCast>(fieldRetType, allocate->GetResult(), parentBlock);
    typecast->MoveAfter(storeMemberVar);

    // 4. replace user
    ReplaceOperandWithAutoEnvWrapperClass(*fieldRetVal, *typecast->GetResult(), {storeMemberVar});
}

void ClosureConversion::CastRawArrayInitByValueArgIfNeed(RawArrayInitByValue& e)
{
    /** %0: Int64 = Constant(1)
     *  %1: RawArray<$AutoEnvGenericBase<Bool>>& = RawArrayAllocate(RawArray<$AutoEnvGenericBase<Unit>>, %0)
     *  %2: $AutoEnvInstBase_Bool = xxx
     *  %3: Unit = RawArrayInitByValue(%1, %0, %2)
     *
     *  in `RawArrayInitByValue`, type between %1 and %2 is mismatched,
     *  $AutoEnvInstBase_Bool is sub type of $AutoEnvGenericBase<Bool>, we can cast type from sub type to parent type
     */
    auto rawArrayType = StaticCast<RawArrayType*>(e.GetRawArray()->GetType()->StripAllRefs());
    auto expectedType = std::vector<Type*>{rawArrayType->GetElementType()};
    auto initValue = std::vector<Value*>{e.GetInitValue()};
    const size_t opOffset = 2;
    auto index = OperandNeedTypeCast(initValue, expectedType, opOffset);
    if (!index.empty()) {
        AddTypeCastForOperand({&e, index}, builder);
    }
}

void ClosureConversion::CastTypeCastArgIfNeed(ClassStaticCast& e)
{
    auto srcType = e.GetSourceType()->StripAllRefs();
    auto targetType = e.GetTargetType()->StripAllRefs();
    if (targetType->IsAutoEnvInstBase() && (srcType->IsAny() || IsAutoEnvGenericType(*srcType))) {
        WrapTypeCastSrcVal(e);
    }
}

void ClosureConversion::WrapTypeCastSrcVal(ClassStaticCast& typecast)
{
    /** A wrapper provides the instantiated entry point for a generic closure.
     *  convert from:
     *  %0: $AutoEnvGenericBase& = xxx
     *  %1: $AutoEnvInstBase& = ClassStaticCast(%0)
     *
     *  to:
     *  %0: $AutoEnvGenericBase& = xxx
     *  %2: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %3: Unit = StoreElementRef(%0, %2, 0)
     *  %1: $AutoEnvInstBase& = ClassStaticCast(%2)
     *
     *  For Any, the target's superclass gives the generic base and its function-signature type arguments.
     *  convert from:
     *  %0: Any& = xxx
     *  %1: $AutoEnvInstBase& = ClassStaticCast(%0)
     *
     *  to:
     *  %0: Any& = xxx
     *  %2: $AutoEnvGenericBase& = ClassStaticCast(%0)
     *  %3: $AutoEnvWrapperClass& = Allocate($AutoEnvWrapperClass)
     *  %4: Unit = StoreElementRef(%2, %3, 0)
     *  %1: $AutoEnvInstBase& = ClassStaticCast(%3)
     */
    // 1. Prepare the value for the wrapper's $AutoEnvGenericBase field.
    auto targetTypeNoRef = StaticCast<ClassType*>(typecast.GetTargetType()->StripAllRefs());
    auto parentBlock = typecast.GetParentBlock();
    auto srcVal = typecast.GetSourceValue();
    auto srcType = srcVal->GetType()->StripAllRefs();
    auto memberVar = srcVal;
    if (srcType->IsAny()) {
        auto genericBaseType = builder.WithModal(targetTypeNoRef->GetSuperClassTy(&builder), srcType->GetModalInfo());
        auto genericBaseRefType = builder.GetType<RefType>(genericBaseType);
        auto castToGenericBase = builder.CreateExpression<ClassStaticCast>(
            typecast.GetDebugLocation(), genericBaseRefType, srcVal, parentBlock);
        castToGenericBase->MoveBefore(&typecast);
        memberVar = castToGenericBase->GetResult();
    }

    // 2. Create and initialize the wrapper.
    auto autoEnvWrapperDef = GetOrCreateAutoEnvWrapper(*targetTypeNoRef);
    auto [autoEnvWrapperType, autoEnvWrapperRefType] =
        GetModalAwareAutoEnvWrapperTypes(builder, *autoEnvWrapperDef, *srcType);
    auto allocate = builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, parentBlock);
    allocate->MoveBefore(&typecast);
    auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
        builder.GetUnitTy(), memberVar, allocate->GetResult(), std::vector<uint64_t>{0}, parentBlock);
    storeMemberVar->MoveAfter(allocate);

    // 3. Cast the wrapper to $AutoEnvInstBase.
    typecast.ReplaceOperand(srcVal, allocate->GetResult());
}

void ClosureConversion::CastSpawnArgIfNeed(SpawnBase& e)
{
    if (!e.IsExecuteClosure()) {
        // only check executeClosure, skip future Execute
        return;
    }
    /** cj code `spawn { 0 }` is translated to
     *  %0: ()->Int64 = lambda { reteurn 0 }
     *  %1: Future<Int64> = Spawn(%0)
     *
     *  after redundant future removing, codegen is expected to use Future.executeClosure which declared in std.core
     *  however, param type of `executeClosure` is `()->T`, it has gap to %0 which type is `()->Int64`
     *  closure type of `()->T` is Class-$AutoEnvGenericBase, closure type of `()->Int64` is Class-$AutoEnvInstBase
     *  Class-$AutoEnvGenericBase is parent type of Class-$AutoEnvInstBase
     *  we can cast type from sub type to parent type
     */
    auto funcType = e.GetExecuteClosure()->GetFuncType();
    auto index = OperandNeedTypeCast({e.GetClosure()}, funcType->GetParamTypes(), 0);
    if (!index.empty()) {
        AddTypeCastForOperand({&e, index}, builder);
    }
}

void ClosureConversion::ModifyTypeMismatchInExpr()
{
    Utils::ProfileRecorder recorder("ClosureConversion", "ModifyTypeMismatchInExpr");
    auto preVisit = [this](Expression& e) {
        if (auto apply = DynamicCast<ApplyBase*>(&e)) {
            CastApplyArgAndRetIfNeed(*apply);
        } else if (auto dy = DynamicCast<DynamicDispatch*>(&e)) {
            CastInvokeRetIfNeed(*dy);
        } else if (auto enumRes = EnumConstructorNeedTypeCast(e); enumRes.first) {
            AddTypeCastForOperand({&e, enumRes.second}, builder);
        } else if (auto tupleRes = TupleNeedTypeCast(e); tupleRes.first) {
            AddTypeCastForOperand({&e, tupleRes.second}, builder);
        } else if (auto getEleRef = DynamicCast<GetElementRef*>(&e)) {
            CastGetElementRefRetIfNeed(*getEleRef);
        } else if (auto field = DynamicCast<Field*>(&e)) {
            if (FieldRetValNeedWrapper(*field, builder)) {
                WrapFieldRetVal(*field);
            }
        } else if (auto rawArr = DynamicCast<RawArrayInitByValue*>(&e)) {
            CastRawArrayInitByValueArgIfNeed(*rawArr);
        } else if (auto cast = DynamicCast<ClassStaticCast*>(&e)) {
            CastTypeCastArgIfNeed(*cast);
        } else if (auto spawn = DynamicCast<SpawnBase*>(&e)) {
            CastSpawnArgIfNeed(*spawn);
        }
        return VisitResult::CONTINUE;
    };
    for (auto func : package.GetGlobalFuncsWithBody()) {
        if (func->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        Visitor::Visit(*func, preVisit);
    }
}

void ClosureConversion::ModifyTypeMismatchInFunc(Function& func, size_t paramIndex)
{
    // 1. create $Auto_Env_wrapper def
    auto param = func.GetParam(paramIndex);
    auto paramType = param->GetType()->StripAllRefs();
    auto autoEnvWrapperDef = GetOrCreateAutoEnvWrapper(*StaticCast<ClassType*>(paramType));

    // 2. create $Auto_Env_wrapper object
    auto parentBlock = func.GetBody()->GetEntryBlock();
    auto autoEnvWrapperType = autoEnvWrapperDef->GetType();
    auto autoEnvWrapperRefType = builder.GetType<RefType>(autoEnvWrapperType);
    auto allocate = builder.CreateExpression<Allocate>(autoEnvWrapperRefType, autoEnvWrapperType, parentBlock);
    parentBlock->InsertExprIntoHead(*allocate);

    // 3. store member var
    auto memberVar = param;
    auto storeMemberVar = builder.CreateExpression<StoreElementRef>(
        builder.GetUnitTy(), memberVar, allocate->GetResult(), std::vector<uint64_t>{0}, parentBlock);
    storeMemberVar->MoveAfter(allocate);

    // 4. typecast from $Auto_Env_xxx_wrapper to $Auto_Env_InstBase
    auto typecast = builder.CreateExpression<ClassStaticCast>(param->GetType(), allocate->GetResult(), parentBlock);
    typecast->MoveAfter(storeMemberVar);

    // 5. replace user
    ReplaceOperandWithAutoEnvWrapperClass(*param, *typecast->GetResult(), {storeMemberVar});
}

void ClosureConversion::ModifyTypeMismatchInVTable()
{
    for (auto func : package.GetGlobalFuncsWithBody()) {
        if (func->TestAttr(Attribute::SKIP_ANALYSIS)) {
            continue;
        }
        auto rawFuncType = func->Get<OverrideSrcFuncType>();
        if (rawFuncType == nullptr) {
            continue;
        }
        auto rawParamTypes = rawFuncType->GetParamTypes();
        auto paramTypes = func->GetFuncType()->GetParamTypes();
        CJC_ASSERT(rawParamTypes.size() == paramTypes.size());
        for (size_t i = 0; i < rawParamTypes.size(); ++i) {
            if (rawParamTypes[i]->StripAllRefs()->IsAutoEnvGenericBase() &&
                paramTypes[i]->StripAllRefs()->IsAutoEnvInstBase()) {
                ModifyTypeMismatchInFunc(*func, i);
            }
        }
    }
}

void ClosureConversion::Convert()
{
    ConvertGlobalFunctions();
    auto nestedFuncs = CollectNestedFunctions();
    InlineLambda(nestedFuncs);
    nestedFuncs = CollectNestedFunctions();
    ConvertNestedFunctions(nestedFuncs);
    ConvertExpressions();
    LiftType();
    ModifyTypeMismatchInVTable();
    ModifyTypeMismatchInExpr();
    CreateVTableForAutoEnvDef();
}
