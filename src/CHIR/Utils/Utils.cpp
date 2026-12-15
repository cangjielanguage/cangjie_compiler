// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements utils API for CHIR
 */

#include "cangjie/CHIR/Utils/Utils.h"

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Package.h"
#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/Utils/Visitor/Visitor.h"
#include "cangjie/Utils/CheckUtils.h"
#include "cangjie/Utils/ConstantsUtils.h"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <optional>
#include <stack>

namespace Cangjie::CHIR {
bool CheckFuncName(const Function& func, const FuncInfo& funcInfo)
{
    return func.GetSrcCodeIdentifier() == funcInfo.funcName;
}

bool CheckParentTy(const Function& func, const FuncInfo& funcInfo)
{
    if (funcInfo.parentTy == NOT_CARE) {
        return true;
    }

    auto parentType = func.GetParentCustomTypeOrExtendedType();
    if (parentType == nullptr) {
        return funcInfo.parentTy.empty();
    }
    if (funcInfo.parentTy == ANY_TYPE) {
        return true;
    }
    std::string parentName;
    if (auto customTy = DynamicCast<const CustomType*>(parentType)) {
        parentName = customTy->GetCustomTypeDef()->GetSrcCodeIdentifier();
    } else if (auto builtinTy = DynamicCast<const BuiltinType*>(parentType)) {
        parentName = builtinTy->ToSrcCodeString();
    } else {
        CJC_ABORT();
    }
    return parentName == funcInfo.parentTy;
}

bool CheckParametersTy(const Function& funcBase, const FuncInfo& funcInfo)
{
    bool needToMatchArgsNum = true;
    auto paramTys = funcBase.GetFuncType()->GetParamTypes();
    if (funcBase.IsMemberFunc() && !funcBase.TestAttr(Attribute::STATIC)) {
        CJC_ASSERT(!paramTys.empty());
        paramTys.erase(paramTys.begin());
    }
    size_t loopCnt = funcInfo.params.size() < paramTys.size() ? funcInfo.params.size() : paramTys.size();
    for (size_t i = 0; i < loopCnt; ++i) {
        std::string expectedArgTyStr = funcInfo.params[i];
        if (expectedArgTyStr == ANY_TYPE) {
            continue;
        }
        if (expectedArgTyStr == NOT_CARE) {
            needToMatchArgsNum = false;
            break;
        }
        if (expectedArgTyStr != paramTys[i]->ToSrcCodeString()) {
            return false;
        }
    }
    // expect:  func foo(a, b, c, NOT_CARE)
    // in fact: func foo(a, b, c)
    // then, `funcInfo.params.size()` is 4 and `args.size()` is 3, but we set `NOT_CARE` as 4th arg,
    // that means we don't care about what's next or if there is next
    // well, if we expect `func foo(a, b, c, NOT_CARE, d, e, f)`, and we still can match `func foo(a, b, c)`
    // so we should use `ANY_TYPE` instead of `NOT_CARE` in this case
    if (funcInfo.params.size() > loopCnt && funcInfo.params[loopCnt] == NOT_CARE) {
        needToMatchArgsNum = false;
    }
    if (needToMatchArgsNum && funcInfo.params.size() != paramTys.size()) {
        return false;
    }
    return true;
}

bool CheckReturnTy(const Function& func, const FuncInfo& funcInfo)
{
    if (funcInfo.returnTy == NOT_CARE || funcInfo.returnTy == ANY_TYPE) {
        return true;
    }
    auto returnTy = func.GetReturnType();
    CJC_NULLPTR_CHECK(returnTy);
    return returnTy->ToSrcCodeString() == funcInfo.returnTy;
}

bool CheckPkgName(const Function& func, const FuncInfo& funcInfo)
{
    if (funcInfo.pkgName == NOT_CARE || funcInfo.pkgName == ANY_TYPE) {
        return true;
    }
    return funcInfo.pkgName == func.GetPackageName();
}

bool IsExpectedFunction(const Function& func, const FuncInfo& funcInfo)
{
    return CheckFuncName(func, funcInfo) && CheckParentTy(func, funcInfo) && CheckParametersTy(func, funcInfo) &&
        CheckReturnTy(func, funcInfo) && CheckPkgName(func, funcInfo);
}

void PrintOptInfo(const Expression& e, bool debug, const std::string& optName)
{
    if (!debug) {
        return;
    }
    auto& position = e.GetDebugLocation();
    std::string strPos = "in the line:" + std::to_string(position.GetBeginPos().line) +
        " and the column:" + std::to_string(position.GetBeginPos().column);
    std::string message = "The " + e.GetExprKindName() + " node " + strPos + ", was optimized by " + optName;
    std::cout << message << std::endl;
}

FuncKind GetFuncKindFromAST(const AST::FuncDecl& func)
{
    if (func.isGetter) {
        return FuncKind::GETTER;
    }
    if (func.isSetter) {
        return FuncKind::SETTER;
    }
    if (func.IsFinalizer()) {
        return FuncKind::FINALIZER;
    }
    if (func.TestAttr(AST::Attribute::MAIN_ENTRY)) {
        return FuncKind::MAIN_ENTRY;
    }
    if (func.TestAttr(AST::Attribute::MACRO_FUNC)) {
        return FuncKind::MACRO_FUNC;
    }
    if (func.TestAttr(AST::Attribute::PRIMARY_CONSTRUCTOR)) {
        if (func.TestAttr(AST::Attribute::IN_STRUCT)) {
            return FuncKind::PRIMAL_STRUCT_CONSTRUCTOR;
        } else if (func.TestAttr(AST::Attribute::IN_CLASSLIKE)) {
            return FuncKind::PRIMAL_CLASS_CONSTRUCTOR;
        } else {
            CJC_ABORT();
        }
    } else if (func.TestAttr(AST::Attribute::CONSTRUCTOR)) {
        if (func.TestAttr(AST::Attribute::IN_STRUCT)) {
            return FuncKind::STRUCT_CONSTRUCTOR;
        } else if (func.TestAttr(AST::Attribute::IN_CLASSLIKE)) {
            return FuncKind::CLASS_CONSTRUCTOR;
        } else {
            CJC_ABORT();
        }
    }
    if (func.TestAnyAttr(AST::Attribute::HAS_INITIAL)) {
        return FuncKind::DEFAULT_PARAMETER_FUNC;
    }
    return FuncKind::DEFAULT;
}

bool IsVirtualFunction(const Function& funcDecl)
{
    // rule 1: global function is not virtual function
    auto parent = funcDecl.GetParentCustomTypeDef();
    if (parent == nullptr) {
        return false;
    }

    // rule 2: function declared in struct, enum and extend def is not virtual function
    auto parentClass = DynamicCast<const ClassDef*>(parent);
    if (parentClass == nullptr) {
        return false;
    }

    // function declared in interface, must be virtual function
    if (parentClass->IsInterface()) {
        return true;
    }

    /**
     * A special case:
     * class A {
     *     // The following functions are not semantic virtual functions since the class is not `open`,
     *     // they will never be overrode even if they have `open` flag.
     *     public open func foo() {}
     *     open func goo() {}
     * }
     */
    // rule 3: if parent class is not open, this function is not virtual function
    auto isInNonOpenClass = !parentClass->CanBeInherited();
    if (isInNonOpenClass) {
        return false;
    }

    // static function declared in open class or interface, also need add to vtable
    if (funcDecl.TestAttr(Attribute::STATIC)) {
        return true;
    }

    // rule 4: constructors and de-constructors are not virtual function
    if (funcDecl.GetFuncKind() == FuncKind::CLASS_CONSTRUCTOR ||
        funcDecl.GetFuncKind() == FuncKind::FINALIZER) {
        return false;
    }

    // rule 5: generic instantiated function, is not virtual function
    if (funcDecl.TestAttr(Attribute::GENERIC_INSTANTIATED)) {
        return false;
    }

    // rule 6: only public or protected function has the opportunity to be overridden
    if (!funcDecl.TestAttr(Attribute::PUBLIC) && !funcDecl.TestAttr(Attribute::PROTECTED)) {
        return false;
    }

    // rule 7: if the base function has open modifier, or override modifier, or is abstract,
    // it must be virtual function
    return funcDecl.TestAttr(Attribute::VIRTUAL) || funcDecl.TestAttr(Attribute::ABSTRACT) ||
        funcDecl.TestAttr(Attribute::OVERRIDE);
}

bool IsInterfaceStaticMethod(const Function& func)
{
    auto parent = func.GetParentCustomTypeDef();
    if (parent == nullptr) {
        return false;
    }
    auto parentClass = DynamicCast<const ClassDef*>(parent);
    if (parentClass == nullptr) {
        return false;
    }
    if (!parentClass->IsInterface()) {
        return false;
    }
    return func.TestAttr(Attribute::STATIC);
}

struct VisitStackElem {
    Block* bb;
    std::vector<Block*> successors;
    VisitStackElem(Block* bb, std::vector<Block*>&& successors) : bb(bb), successors(std::move(successors))
    {
    }
};

std::vector<Block*> GetReachableSuccessors(Block* bb)
{
    std::vector<Block*> successors;
    for (auto succ : bb->GetSuccessors()) {
        if (!succ->TestAttr(Attribute::UNREACHABLE)) {
            successors.push_back(succ);
        }
    }
    return successors;
}

std::deque<Block*> TopologicalSort(Block* entrybb)
{
    CJC_NULLPTR_CHECK(entrybb);
    std::deque<Block*> res;

    if (entrybb->TestAttr(Attribute::UNREACHABLE)) {
        return res;
    }

    std::unordered_set<Block*> visited;
    std::stack<VisitStackElem> visitStack;

    visited.insert(entrybb);
    visitStack.emplace(entrybb, GetReachableSuccessors(entrybb));

    while (!visitStack.empty()) {
        while (!visitStack.top().successors.empty()) {
            auto lastSuc = visitStack.top().successors.back();
            visitStack.top().successors.pop_back();
            if (auto [_, hasInserted] = visited.emplace(lastSuc); hasInserted) {
                visitStack.emplace(lastSuc, GetReachableSuccessors(lastSuc));
            }
        }

        do {
            res.emplace_front(visitStack.top().bb);
            visitStack.pop();
        } while (!visitStack.empty() && visitStack.top().successors.empty());
    };

    return res;
}

void AddExpressionsToGlobalInitFunc(const Function& initFunc, const std::vector<Expression*>& insertExpr)
{
    auto visitAction = [&insertExpr](Expression& expr) {
        if (expr.GetExprKind() != ExprKind::STORE) {
            return VisitResult::CONTINUE;
        }
        auto storeNode = static_cast<Store*>(&expr);
        if (storeNode->GetLocation()->GetSrcCodeIdentifier() != GV_PKG_INIT_ONCE_FLAG) {
            return VisitResult::CONTINUE;
        }
        auto parent = expr.GetParentBlock();
        const auto& exprs = parent->GetExpressions();
        for (auto it : insertExpr) {
            it->MoveBefore(exprs.back());
        }
        return VisitResult::STOP;
    };
    Visitor::Visit(initFunc, visitAction);
}

std::vector<Ptr<AST::VarDecl>> GetStaticMemberVars(const AST::InheritableDecl& decl)
{
    std::vector<Ptr<AST::VarDecl>> memberVars;
    auto members = decl.GetMemberDeclPtrs();
    for (auto& member : members) {
        if (member->astKind == AST::ASTKind::VAR_DECL && member->TestAttr(AST::Attribute::STATIC)) {
            memberVars.emplace_back(StaticCast<AST::VarDecl*>(member.get()));
        }
    }
    return memberVars;
}

std::vector<Ptr<AST::VarDecl>> GetNonStaticMemberVars(const AST::InheritableDecl& decl)
{
    std::vector<Ptr<AST::VarDecl>> memberVars;
    auto members = decl.GetMemberDeclPtrs();
    for (auto& member : members) {
        if (member->astKind == AST::ASTKind::VAR_DECL && !member->TestAttr(AST::Attribute::STATIC)) {
            memberVars.emplace_back(StaticCast<AST::VarDecl*>(member.get()));
        }
    }
    return memberVars;
}

std::vector<Ptr<AST::VarDecl>> GetNonStaticSuperMemberVars(const AST::ClassLikeDecl& classLikeDecl)
{
    if (auto classDecl = DynamicCast<const AST::ClassDecl*>(&classLikeDecl); classDecl) {
        auto superClassDecl = classDecl->GetSuperClassDecl();
        if (superClassDecl != nullptr) {
            auto grandSuperMemberVars = GetNonStaticSuperMemberVars(*superClassDecl);
            auto superMemberVars = GetNonStaticMemberVars(*superClassDecl);
            grandSuperMemberVars.insert(grandSuperMemberVars.end(), superMemberVars.begin(), superMemberVars.end());
            return grandSuperMemberVars;
        }
    }

    return std::vector<Ptr<AST::VarDecl>>{};
}

bool IsCrossPackage(const Cangjie::Position& pos, const std::string& currentPackage, DiagnosticEngine& diag)
{
    if (diag.GetSourceManager().GetSource(pos.fileID).packageName.has_value()) {
        if (currentPackage != diag.GetSourceManager().GetSource(pos.fileID).packageName.value()) {
            return true;
        }
    }
    return false;
}

bool IsNestedBlockOf(const BlockGroup* blockGroup, const BlockGroup* scope)
{
    CJC_NULLPTR_CHECK(blockGroup);
    CJC_NULLPTR_CHECK(scope);
    if (blockGroup == scope) {
        return true;
    }
    if (auto ownerExpr = blockGroup->GetOwnerExpression()) {
        return IsNestedBlockOf(ownerExpr->GetParentBlockGroup(), scope);
    }
    return false;
}

Type* CreateNewTypeWithArgs(Type& oldType, const std::vector<Type*>& newArgs, CHIRBuilder& builder)
{
    if (newArgs.empty()) {
        return &oldType;
    }
    Type* newType = nullptr;
    switch (oldType.GetTypeKind()) {
        case Type::TypeKind::TYPE_TUPLE:
            newType = builder.GetType<TupleType>(newArgs, oldType.GetModalInfo());
            break;
        case Type::TypeKind::TYPE_STRUCT:
            newType = builder.GetType<StructType>(StaticCast<const StructType&>(oldType).GetStructDef(),
                newArgs, oldType.GetModalInfo());
            break;
        case Type::TypeKind::TYPE_ENUM: {
            auto& enumType = StaticCast<const EnumType&>(oldType);
            newType = builder.GetType<EnumType>(enumType.GetEnumDef(), newArgs, oldType.GetModalInfo());
            break;
        }
        case Type::TypeKind::TYPE_FUNC: {
            std::vector<Type*> paramTys{newArgs.begin(), newArgs.end() - 1};
            Type* retTy = newArgs.back();
            auto hasVarArg = StaticCast<const FuncType&>(oldType).HasVarArg();
            newType = builder.GetType<FuncType>(paramTys, retTy, hasVarArg, oldType.IsCFunc(), oldType.GetModalInfo());
            break;
        }
        case Type::TypeKind::TYPE_CLASS:
            newType = builder.GetType<ClassType>(StaticCast<const ClassType&>(oldType).GetClassDef(),
                newArgs, oldType.GetModalInfo());
            break;
        case Type::TypeKind::TYPE_REFTYPE:
            CJC_ASSERT(newArgs.size() == 1);
            newType = builder.GetType<RefType>(newArgs[0]);
            break;
        case Type::TypeKind::TYPE_CPOINTER:
            CJC_ASSERT(newArgs.size() == 1);
            newType = builder.GetType<CPointerType>(newArgs[0], oldType.GetModalInfo());
            break;
        case Type::TypeKind::TYPE_RAWARRAY:
            CJC_ASSERT(newArgs.size() == 1);
            newType = builder.GetType<RawArrayType>(newArgs[0],
                StaticCast<const RawArrayType&>(oldType).GetDims(), oldType.GetModalInfo());
            break;
        case Type::TypeKind::TYPE_VARRAY:
            CJC_ASSERT(newArgs.size() == 1);
            newType = builder.GetType<VArrayType>(newArgs[0],
                StaticCast<const VArrayType&>(oldType).GetSize(), oldType.GetModalInfo());
            break;
        case Type::TypeKind::TYPE_BOXTYPE:
            CJC_ASSERT(newArgs.size() == 1);
            newType = builder.GetType<BoxType>(newArgs[0]);
            break;
        default:
            CJC_ABORT();
            break;
    }
    return newType;
}

// replace generic type with instantiated type
Type* ReplaceRawGenericArgType(
    Type& type, const std::unordered_map<const GenericType*, Type*>& replaceTable, CHIRBuilder& builder)
{
    // nothing to replace, just return `type` itself
    if (replaceTable.empty()) {
        return &type;
    }
    // e.g. class A<T> { func foo<T, U>() {} }
    // if `type` is `foo::T`, return instantiated type
    // if `type` is `foo::U`, return `U`
    auto genericTy = DynamicCast<GenericType*>(&type);
    if (genericTy != nullptr) {
        auto dataType = StaticCast<GenericType*>(genericTy->GetDataType(builder));
        auto it = replaceTable.find(dataType);
        if (it != replaceTable.end()) {
            return builder.WithModal(it->second, genericTy->GetModalInfo());
        } else {
            return &type;
        }
    }
    auto typeArgs = type.GetTypeArgs();
    std::vector<Type*> newArgs;
    newArgs.reserve(typeArgs.size());
    bool changed = false;
    for (auto argTy : typeArgs) {
        auto instantiated = ReplaceRawGenericArgType(*argTy, replaceTable, builder);
        changed = changed || instantiated != argTy;
        newArgs.emplace_back(instantiated);
    }
    return changed ? CreateNewTypeWithArgs(type, newArgs, builder) : &type;
}

Type* ReplaceThisTypeToConcreteType(Type& type, Type& concreteType, CHIRBuilder& builder)
{
    auto derefType = type.StripAllRefs();
    if (derefType->IsThis()) {
        return builder.WithModal(&concreteType, derefType->GetModalInfo());
    }
    std::vector<Type*> newArgs;
    for (auto argTy : type.GetTypeArgs()) {
        newArgs.emplace_back(ReplaceThisTypeToConcreteType(*argTy, concreteType, builder));
    }
    return CreateNewTypeWithArgs(type, newArgs, builder);
}

FuncType* ConvertRealFuncTypeToVirtualFuncType(const FuncType& type, CHIRBuilder& builder)
{
    auto realParams = type.GetParamTypes();
    CJC_ASSERT(!realParams.empty());
    auto paramInVtable = std::vector<Type*>{realParams.begin() + 1, realParams.end()};
    return builder.GetType<FuncType>(paramInVtable, builder.GetType<UnitType>());
}

std::pair<Value*, std::vector<Expression*>> TypeCastIfNeeded(
    Value& val, Type& expectedTy, CHIRBuilder& builder, Block& parentBlock, const DebugLocation& loc, bool needCheck)
{
    // Do not cast a nothing type value, otherwise it will mess up the dead code elimination
    if (val.GetType()->IsNothing()) {
        return {&val, {}};
    }
    if (val.GetType() != &expectedTy) {
        std::vector<Expression*> newExprs;
        Value* tmpValue = &val;
        if (val.GetType()->StripAllRefs()->IsGeneric() && val.GetType()->IsRef()) {
            auto load = builder.CreateExpression<Load>(val.GetType()->StripAllRefs(), &val, &parentBlock);
            newExprs.emplace_back(load);
            tmpValue = load->GetResult();
        }
        Expression* ret = nullptr;
        if (tmpValue->GetType()->IsNumericLike() && expectedTy.IsNumericLike()) {
            ret = builder.CreateExpression<NumericCast>(
                loc, &expectedTy, tmpValue, OverflowStrategy::NA, &parentBlock);
        } else {
            ret = builder.CreateExpression<ClassStaticCast>(loc, &expectedTy, tmpValue, &parentBlock);
        }
        newExprs.emplace_back(ret);
        ret->Set<NeedCheckCast>(needCheck);
        return {ret->GetResult(), newExprs};
    }
    return {&val, {}};
}

static bool HasGenericInNonFuncScope(const Type& type)
{
    bool hasGenericInNonFuncScope = false;
    auto visitor = [&hasGenericInNonFuncScope](const Type& type) {
        if (type.IsFunc()) {
            return false;
        }
        if (type.IsGeneric()) {
            hasGenericInNonFuncScope = true;
        }
        return true;
    };
    type.VisitTypeRecursively(visitor);
    return hasGenericInNonFuncScope;
}

std::pair<Value*, std::vector<Expression*>> TransformGenericIfNeeded(
    Value& val, Type& expectedTy, CHIRBuilder& builder, Block& parentBlock, const DebugLocation& loc, bool needCheck)
{
    (void)needCheck;
    // Specially, the cast for generation/de-generation enum still use type-cast
    if (val.GetType()->IsEnum() && (expectedTy.IsTuple() || expectedTy.IsUnsignedInteger())) {
        return {nullptr, {}};
    }
    if ((val.GetType()->IsTuple() || val.GetType()->IsUnsignedInteger()) && expectedTy.IsEnum()) {
        return {nullptr, {}};
    }

    // this should be deleted after supported by codegen
    if (val.GetType()->IsStructArray() && expectedTy.IsStructArray()) {
        return {nullptr, {}};
    }

    if (HasGenericInNonFuncScope(expectedTy) && !HasGenericInNonFuncScope(*val.GetType())) {
        auto ret = builder.CreateExpression<CastToGeneric>(loc, &expectedTy, &val, &parentBlock);
        return {ret->GetResult(), {ret}};
    } else if (HasGenericInNonFuncScope(*val.GetType()) && !HasGenericInNonFuncScope(expectedTy)) {
        auto ret = builder.CreateExpression<CastToConcrete>(loc, &expectedTy, &val, &parentBlock);
        return {ret->GetResult(), {ret}};
    }
    return {nullptr, {}};
}

bool LeftTypeIsBoxOfRightType(const Type& left, const Type& right)
{
    // BoxType must be ref
    if (!left.IsRef()) {
        return false;
    }
    auto boxType = DynamicCast<const BoxType*>(StaticCast<const RefType&>(left).GetBaseType());
    if (boxType == nullptr) {
        return false;
    }

    return &right == boxType->GetBaseType();
}

/*
How a struct or copy type is converted to interface:

for a general struct S @~local, when converted to interface I @local?, it is boxed as I @~local,
then trivially converted to I @local?.
for a general struct S @~local, when converted to interface I @~local, it is trivial.
for a general struct S @local?/@local!, when converted to interface I @local?, it is boxed directly on region.
for a general struct S @local!, when converted to interface I @local!, it is boxed directly on region.

for a copy type S @any mode, when converted to interface I @local?, it is first converted to S @~local,
then boxed to I @~local, then trivially converted.
for a copy type S @any mode, when converted to interface I @local!, it is directly boxed on region.
for a copy type S @any mode, when converted to interface I @~local, it is first converted to S @~local,
then boxed to I @~local.

when a class or generic type (without copyable upperbound) is converted to interface, the operation is trivial,
no region required.

Iff boxed on region, a region is required (CHIR should check when a function has such operation,
a region must be opened).
*/
static Value* BoxValueToReference(Value& value, Type& target, CHIRBuilder& builder, Block& block,
    const DebugLocation& loc, std::vector<Expression*>& expressions)
{
    auto targetClass = DynamicCast<ClassType>(target.StripAllRefs());
    auto sourceType = value.GetType();
    bool toInterface = targetClass && targetClass->GetClassDef()->IsInterface();
    bool copyable = toInterface && sourceType->IsCopyable(builder);
    auto targetMode = target.StripAllRefs()->GetModalInfo().Local();

    // A heap box can be widened to a maybe-local interface without changing its storage.
    auto boxTarget = &target;
    if (toInterface && targetMode == Mode::MAYBE && (copyable || !sourceType->IsModal())) {
        boxTarget = target.GetDataType(builder);
    }
    auto source = &value;
    if (copyable && targetMode != Mode::MUST && sourceType->IsModal()) {
        auto [converted, casts] = TypeCastIfNeeded(
            value, *sourceType->GetDataType(builder), builder, block, loc, false);
        expressions.insert(expressions.end(), casts.begin(), casts.end());
        source = converted;
    }
    auto box = builder.CreateExpression<Box>(loc, boxTarget, source, &block);
    expressions.emplace_back(box);
    auto [converted, casts] = TypeCastIfNeeded(*box->GetResult(), target, builder, block, loc, false);
    expressions.insert(expressions.end(), casts.begin(), casts.end());
    return converted;
}

std::pair<Value*, std::vector<Expression*>> BoxIfNeeded(
    Value& val, Type& expectedTy, CHIRBuilder& builder, Block& parentBlock, const DebugLocation& loc, bool needCheck)
{
    (void)needCheck;
    auto srcTy = val.GetType();
    auto srcIsValueTy = srcTy->IsValueType();
    if (auto ref = DynamicCast<RefType*>(srcTy)) {
        CJC_ASSERT(!ref->GetBaseType()->IsRef());
        srcIsValueTy = ref->GetBaseType()->IsValueType();
    }
    auto srcIsReferenceTy = srcTy->IsRef() && StaticCast<RefType*>(srcTy)->GetBaseType()->IsReferenceType();

    auto dstIsValueTy = expectedTy.IsValueType();
    if (auto ref = DynamicCast<RefType*>(&expectedTy)) {
        CJC_ASSERT(!ref->GetBaseType()->IsRef());
        dstIsValueTy = ref->GetBaseType()->IsValueType();
    }
    auto dstIsReferenceTy = expectedTy.IsRef() && StaticCast<RefType*>(&expectedTy)->GetBaseType()->IsReferenceType();
    if (srcIsValueTy && dstIsReferenceTy) {
        std::vector<Expression*> newExprs;
        auto boxSrcVal = &val;
        if (srcTy->IsRef()) {
            auto loadSrc = builder.CreateExpression<Load>(
                loc, StaticCast<RefType*>(srcTy)->GetBaseType(), boxSrcVal, &parentBlock);
            newExprs.emplace_back(loadSrc);
            boxSrcVal = loadSrc->GetResult();
        }
        auto result = BoxValueToReference(*boxSrcVal, expectedTy, builder, parentBlock, loc, newExprs);
        return {result, std::move(newExprs)};
    } else if (srcIsReferenceTy && dstIsValueTy) {
        if (expectedTy.IsRef()) {
            auto ret = builder.CreateExpression<UnBoxToRef>(loc, &expectedTy, &val, &parentBlock);
            return {ret->GetResult(), {ret}};
        } else {
            auto ret = builder.CreateExpression<UnBoxToValue>(loc, &expectedTy, &val, &parentBlock);
            return {ret->GetResult(), {ret}};
        }
    } else if (LeftTypeIsBoxOfRightType(*srcTy, expectedTy)) {
        auto ret = builder.CreateExpression<UnBoxToValue>(loc, &expectedTy, &val, &parentBlock);
        return {ret->GetResult(), {ret}};
    } else if (LeftTypeIsBoxOfRightType(expectedTy, *srcTy)) {
        auto ret = builder.CreateExpression<Box>(loc, &expectedTy, &val, &parentBlock);
        return {ret->GetResult(), {ret}};
    }
    return {nullptr, {}};
}

// this API does not insert the generated expression into the block; caller must append or move them
std::pair<Value*, std::vector<Expression*>> TypeCastOrBoxIfNeeded(
    Value& val, Type& expectedTy, CHIRBuilder& builder, Block& parentBlock, const DebugLocation& loc, bool needCheck)
{
    auto ret = BoxIfNeeded(val, expectedTy, builder, parentBlock, loc, needCheck);
    if (ret.first != nullptr) {
        return ret;
    }
    ret = TransformGenericIfNeeded(val, expectedTy, builder, parentBlock, loc, needCheck);
    if (ret.first != nullptr) {
        return ret;
    }
    return TypeCastIfNeeded(val, expectedTy, builder, parentBlock, loc, needCheck);
}

/*
 * A return conversion is the chain that adapts an already evaluated return expression to the return slot.
 * It can contain a Box, a std.core.Option.Some construction, or both, with ClassStaticCast
 * instructions between or after them. A Box converts a value to a reference representation,
 * such as a struct to its interface. Option.Some is a regular enum constructor in the AST
 * seen by CHIR. It lowers to a Tuple with a constant constructor selector and the value passed to Some.
 * An implicit conversion to ?I or ??I can therefore appear as a Box followed by one or more Some tuples.
 * Modal Sema checks the original return expression.
 *
 * When an allocation in the chain belongs to the caller's region, evaluate the original return expression
 * in the current region, close that region if open, then execute the chain and return.
 * The CHIR return slot is external to the current region. SetMemRegion uses this rule
 * for both region discovery and placement of EndRegion. For try/finally and for-in,
 * the translator keeps the value of the return expression across cleanup or loop exit and completes the
 * conversion on the path that actually returns it.
 *
 * A movable chain is local to a single basic block and each intermediate result is
 * consumed only by the next instruction in the chain. The search starts at the Store
 * and returns instructions in reverse execution order, ending at the first Box or
 * Some. Operand evaluation, including any casts before that first Box or Some, stays
 * in its original place. A return conversion chain must contain a Box or Some.
 */
Value* GetReturnConversionInput(const Expression& expr)
{
    if (auto box = DynamicCast<const Box>(&expr)) {
        return box->GetSourceValue();
    }
    if (auto cast = DynamicCast<const ClassStaticCast>(&expr)) {
        return cast->GetSourceValue();
    }
    auto tuple = DynamicCast<const Tuple>(&expr);
    auto enumType = tuple ? DynamicCast<EnumType>(tuple->GetResult()->GetType()) : nullptr;
    if (!enumType || !enumType->IsOption()) {
        return nullptr;
    }
    const auto elements = tuple->GetElementValues();
    constexpr size_t someOperandCount = 2;
    if (elements.size() != someOperandCount) {
        return nullptr;
    }
    auto selector = DynamicCast<LocalVar>(elements.front());
    return selector && Is<Constant>(selector->GetExpr()) ? elements.back() : nullptr;
}

std::vector<Expression*> FindMovableReturnConversionChain(Store& store)
{
    std::vector<Expression*> chain{&store};
    size_t conversionEnd = 0;
    auto value = store.GetValue();
    while (auto local = DynamicCast<LocalVar>(value)) {
        auto expr = local->GetExpr();
        auto users = local->GetUsers();
        if (expr->GetParentBlock() != store.GetParentBlock() || users.size() != 1 || users.front() != chain.back()) {
            break;
        }
        auto input = GetReturnConversionInput(*expr);
        if (!input || input->GetType()->IsNothing()) {
            break;
        }
        chain.emplace_back(expr);
        if (Is<Box>(expr) || Is<Tuple>(expr)) {
            conversionEnd = chain.size();
        }
        value = input;
    }
    chain.resize(conversionEnd);
    return chain;
}

bool HasNothingType(Type& type)
{
    if (type.IsNothing()) {
        return true;
    }
    if (type.IsFunc()) {
        auto funcType = StaticCast<FuncType*>(&type);
        for (auto param : funcType->GetParamTypes()) {
            if (HasNothingType(*param)) {
                return true;
            }
        }
        return HasNothingType(*funcType->GetReturnType());
    } else if (type.IsTuple()) {
        auto tupleType = StaticCast<TupleType*>(&type);
        for (auto item : tupleType->GetElementTypes()) {
            if (HasNothingType(*item)) {
                return true;
            }
        }
    }
    return false;
}

void ReplaceUsesWithWrapper(Value& curFunc, const Apply* apply, Value& wrapperFunc, bool isForeign)
{
    for (auto user : curFunc.GetUsers()) {
        if (user == apply) {
            continue;
        }
        if (auto applyNode = DynamicCast<ApplyBase*>(user);
            applyNode && !isForeign && applyNode->GetCallee() == &curFunc) {
            continue;
        }
        user->ReplaceOperand(&curFunc, &wrapperFunc);
    }
}

bool IsStaticInit(const AST::FuncDecl& func)
{
    return func.TestAttr(AST::Attribute::STATIC, AST::Attribute::CONSTRUCTOR) && func.identifier == STATIC_INIT_FUNC;
}

bool IsStaticInit(const Function& func)
{
    return func.TestAttr(Attribute::STATIC) &&
        (func.GetFuncKind() == FuncKind::CLASS_CONSTRUCTOR || func.GetFuncKind() == FuncKind::STRUCT_CONSTRUCTOR) &&
        func.GetSrcCodeIdentifier() == STATIC_INIT_FUNC;
}

bool IsSuperOrThisCall(const AST::CallExpr& expr)
{
    if (expr.callKind == AST::CallKind::CALL_SUPER_FUNCTION) {
        return true;
    }
    if (auto baseFunc = DynamicCast<AST::RefExpr*>(expr.baseFunc.get())) {
        return baseFunc->isThis;
    }
    return false;
}

std::unordered_map<const GenericType*, Type*> GetInstMapFromCurDefToCurType(const CustomType& curType)
{
    auto genericTypeArgs = curType.GetCustomTypeDef()->GetGenericTypeParams();
    auto instTypeArgs = curType.GetTypeArgs();
    if (!genericTypeArgs.empty()) {
        CJC_ASSERT(genericTypeArgs.size() == instTypeArgs.size());
    }
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (size_t i = 0; i < genericTypeArgs.size(); ++i) {
        replaceTable.emplace(genericTypeArgs[i], instTypeArgs[i]);
    }

    return replaceTable;
}

std::unordered_map<const GenericType*, Type*> GetInstMapFromCurDefAndExDefToCurType(const CustomType& curType)
{
    auto replaceTable = GetInstMapFromCurDefToCurType(curType);
    for (auto extendDef : curType.GetCustomTypeDef()->GetExtends()) {
        // maybe we can meet `extend<T> A<B<T>> {}`, and `curType` is A<Int32>, then ignore this def,
        // so not need to check `res`
        auto [res, tempTable] = extendDef->GetExtendedType()->CalculateGenericTyMapping(curType);
        replaceTable.merge(tempTable);
    }
    return replaceTable;
}

std::unordered_map<const GenericType*, Type*> GetInstMapFromApply(const ApplyBase& apply, CHIRBuilder& builder)
{
    std::unordered_map<const GenericType*, Type*> instMap;
    auto callee = apply.GetCallee();
    // 1. callee is lambda
    if (auto localVar = DynamicCast<LocalVar*>(callee)) {
        auto lambda = StaticCast<Lambda*>(localVar->GetExpr());
        auto genericTypeParams = lambda->GetGenericTypeParams();
        auto instantiatedTypeArgs = apply.GetInstantiatedTypeArgs();
        CJC_ASSERT(genericTypeParams.size() == instantiatedTypeArgs.size());
        for (size_t i = 0; i < genericTypeParams.size(); ++i) {
            instMap.emplace(genericTypeParams[i], instantiatedTypeArgs[i]);
        }
        return instMap;
    }

    auto func = DynamicCast<Function*>(callee);
    // 2. callee is parameter, we don't know it's lambda or function, and can't get instMap from it
    if (func == nullptr) {
        return instMap;
    }
    // 3. callee is function
    auto customDef = func->GetParentCustomTypeDef();
    if (customDef != nullptr && customDef->IsGenericDef()) {
        auto instParentCustomType = apply.GetInstParentCustomTyOfCallee(builder);
        CJC_NULLPTR_CHECK(instParentCustomType);
        if (auto exDef = DynamicCast<const ExtendDef*>(customDef)) {
            auto newMap = exDef->GetExtendedType()->CalculateGenericTyMapping(*instParentCustomType);
            CJC_ASSERT(newMap.first);
            instMap = std::move(newMap.second);
        } else {
            instMap = GetInstMapFromCurDefToCurType(StaticCast<CustomType&>(*instParentCustomType));
        }
    }
    auto genericTypeParams = func->GetGenericTypeParams();
    auto instantiatedTypeArgs = apply.GetInstantiatedTypeArgs();
    CJC_ASSERT(genericTypeParams.size() == instantiatedTypeArgs.size());
    for (size_t i = 0; i < genericTypeParams.size(); ++i) {
        instMap.emplace(genericTypeParams[i], instantiatedTypeArgs[i]);
    }
    return instMap;
}

void GetAllInstantiatedParentType(ClassType& cur, CHIRBuilder& builder, std::vector<ClassType*>& parents,
    std::set<std::pair<const Type*, const Type*>>* visited)
{
    if (std::find(parents.begin(), parents.end(), &cur) != parents.end()) {
        return;
    }

    for (auto ex : cur.GetCustomTypeDef()->GetExtends()) {
        if (!cur.IsEqualOrInstantiatedTypeOf(*ex->GetExtendedType(), builder, visited)) {
            continue;
        }
        // maybe we can meet `extend<T> A<B<T>> {}`, and `curType` is A<Int32>, then ignore this def,
        // so not need to check `res`
        auto [res, replaceTable] = ex->GetExtendedType()->CalculateGenericTyMapping(cur);
        for (auto interface : ex->GetImplementedInterfaceTys()) {
            std::vector<ClassType*> extendParents;
            GetAllInstantiatedParentType(*interface, builder, extendParents, visited);
            for (size_t i = 0; i < extendParents.size(); ++i) {
                extendParents[i] =
                    Cangjie::StaticCast<ClassType*>(ReplaceRawGenericArgType(*extendParents[i], replaceTable, builder));
                if (std::find(parents.begin(), parents.end(), extendParents[i]) == parents.end()) {
                    parents.emplace_back(extendParents[i]);
                }
            }
        }
    }
    for (auto interface : cur.GetImplementedInterfaceTys(&builder, visited)) {
        GetAllInstantiatedParentType(*interface, builder, parents, visited);
    }
    if (auto superClassTy = cur.GetSuperClassTy(&builder)) {
        GetAllInstantiatedParentType(*superClassTy, builder, parents, visited);
    }
    parents.emplace_back(&cur);
}

void GetInstMapFromCustomDefAndParent(
    const CustomTypeDef& def, std::unordered_map<const GenericType*, CHIR::Type*>& instMap, CHIRBuilder& builder)
{
    if (def.IsExtend()) {
        for (auto parentInterfaceTy : def.GetImplementedInterfaceTys()) {
            auto parentInterfaceDef = parentInterfaceTy->GetCustomTypeDef();
            auto parentInterfaceDefGenericParams = parentInterfaceDef->GetGenericTypeParams();
            auto instParentInterfaceTy =
                StaticCast<ClassType*>(ReplaceRawGenericArgType(*parentInterfaceTy, instMap, builder));
            auto parentInterfaceTypeGenericArgs = instParentInterfaceTy->GetGenericArgs();
            for (size_t i = 0; i < parentInterfaceDefGenericParams.size(); ++i) {
                instMap.emplace(parentInterfaceDefGenericParams[i], parentInterfaceTypeGenericArgs[i]);
            }
            parentInterfaceTy->GetInstMap(instMap, builder);
        }
    } else {
        StaticCast<CustomType*>(def.GetType())->GetInstMap(instMap, builder);
    }
}

Type* CreateBoxTypeRef(Type& baseTy, CHIRBuilder& builder)
{
    auto boxTy = builder.GetType<BoxType>(&baseTy);
    return builder.GetType<RefType>(boxTy);
}

Type* GenericTypeConvertor::ConvertToInstantiatedType(Type& type)
{
    return ReplaceRawGenericArgType(type, instMap, builder);
}

FuncType* ConvertFuncParamsAndRetType(FuncType& input, ConvertTypeFunc& convertor, CHIRBuilder& builder)
{
    std::vector<Type*> newParamTys;
    for (auto oldParamTy : input.GetParamTypes()) {
        newParamTys.emplace_back(convertor(*oldParamTy));
    }
    auto newRetTy = convertor(*input.GetReturnType());
    return builder.GetType<FuncType>(newParamTys, newRetTy, input.HasVarArg(), input.IsCFunc());
}

void CollectNonExtendParentDefs(ClassDef& cur, std::unordered_set<const ClassDef*>& allParents)
{
    auto [_, res] = allParents.emplace(&cur);
    if (!res) {
        return;
    }
    for (auto p : cur.GetImplementedInterfaceDefs()) {
        CollectNonExtendParentDefs(*p, allParents);
    }
    if (auto clsDef = DynamicCast<ClassDef*>(&cur)) {
        if (clsDef->GetSuperClassDef() != nullptr) {
            CollectNonExtendParentDefs(*clsDef->GetSuperClassDef(), allParents);
        }
    }
}

bool ParentDefIsFromExtend(const CustomTypeDef& cur, const ClassDef& parent)
{
    std::unordered_set<const ClassDef*> allParents;
    for (auto p : cur.GetImplementedInterfaceDefs()) {
        CollectNonExtendParentDefs(*p, allParents);
    }
    if (auto clsDef = DynamicCast<const ClassDef*>(&cur)) {
        if (clsDef->GetSuperClassDef() != nullptr) {
            CollectNonExtendParentDefs(*clsDef->GetSuperClassDef(), allParents);
        }
    }
    return &cur != &parent && allParents.find(&parent) == allParents.end();
}

void VisitFuncBlocksInTopoSort(const BlockGroup& funcBody, std::function<VisitResult(Expression&)> preVisit)
{
    auto cmp = [](const Ptr<const Block> b1, const Ptr<const Block> b2) {
        return b1->GetIdentifier() < b2->GetIdentifier();
    };
    auto blocks = Utils::VecToSortedSet<decltype(cmp)>(funcBody.GetBlocks(), cmp);
    auto sortedBlock = TopologicalSort(funcBody.GetEntryBlock());
    for (auto block : sortedBlock) {
        Visitor::Visit(*block, preVisit);
        blocks.erase(block);
    }
    for (auto block : blocks) {
        // for orphan block
        Visitor::Visit(*block, preVisit);
    }
}

std::vector<Type*> GetOutDefDeclaredTypes(const Value& innerDef)
{
    /** normally, we should collect all visible generic types, like:
     * class A<T1> { func foo<T2>() {} }  ==> we need to collect {T1, T2} in order
     * but if `innerDef` is in extend def, we need to handle following cases:
     *   1. extend CPointer<Bool> { static func foo() {} }
     *      there is no visible generic types for function `foo`, but we need to collect `Bool`, and then
     *      for class $Auto_Env_Impl, we need to create class def like `class $Auto_Env_foo<T>`
     *      in user point, assume cj code is like `var a = CPointer<Bool>.foo`, we will create `GetInstantiateValue`
     *      with instantiate type `Bool`(something like `GetInstantiateValue(foo, Bool)`)
     *      so generic type size in class def equals to instantiate type size in `GetInstantiateValue`
     *   2. class B<T1, T2> {}; extend<U1, U2> B<U2, U1> { static func foo() {...} }
     *      if we collect visible generic types for `foo`, it must be {U1, U2} in order, but in user point,
     *      cj code must be like `var a = B<Bool, Int32>.foo`, CHIR expr is `GetInstantiateValue(foo, Bool, Int32)`
     *      so the order is {Bool, Int32}, that means we will use Bool to replace U1, use Int32 to replace U2,
     *      obviously, this is wrong, in fact, we need to use Bool to replace U2, use Int32 to replace U1
     * so, if out decl is extend def, we must modify the following `instArgs`
    */
    auto visiableGenericTypes = GetVisiableGenericTypes(innerDef);
    std::vector<Type*> instArgs(visiableGenericTypes.begin(), visiableGenericTypes.end());
    auto parentFunc = DynamicCast<const Function*>(&innerDef);
    if (parentFunc == nullptr) {
        parentFunc = GetTopLevelFunc(innerDef);
    }
    CJC_NULLPTR_CHECK(parentFunc);
    if (auto exDef = DynamicCast<ExtendDef*>(parentFunc->GetParentCustomTypeDef())) {
        auto exGenericTypes = exDef->GetGenericTypeParams();
        auto exTypeArgs = exDef->GetExtendedType()->GetTypeArgs();
        for (size_t i = 0; i < exGenericTypes.size(); ++i) {
            instArgs.erase(instArgs.begin());
        }
        instArgs.insert(instArgs.begin(), exTypeArgs.begin(), exTypeArgs.end());
    }
    return instArgs;
}

std::pair<std::string, FuncType*> GetFuncTypeFromAutoEnvBaseDef(const ClassDef& autoEnvBaseDef)
{
    auto methods = autoEnvBaseDef.GetMethods();
    CJC_ASSERT(methods.size() == 1);
    return {methods[0]->GetSrcCodeIdentifier(), methods[0]->GetFuncType()};
}

std::pair<std::vector<Type*>, Type*> GetFuncTypeWithoutThisPtrFromAutoEnvBaseType(const ClassType& autoEnvBaseType)
{
    auto typeArgs = autoEnvBaseType.GetGenericArgs();
    if (typeArgs.empty()) {
        auto [_, funcType] = GetFuncTypeFromAutoEnvBaseDef(*autoEnvBaseType.GetClassDef());
        auto paramTypes = funcType->GetParamTypes();
        paramTypes.erase(paramTypes.begin());
        auto retType = funcType->GetReturnType();
        return {paramTypes, retType};
    } else {
        auto paramTypes = std::vector<Type*>(typeArgs.begin(), typeArgs.end() - 1);
        auto retType = typeArgs.back();
        return {paramTypes, retType};
    }
}

size_t GetMethodIdxInAutoEnvObject(const std::string& methodName)
{
    size_t methodIdx = 0;
    if (methodName == GENERIC_VIRTUAL_FUNC) {
        methodIdx = 0;
    } else if (methodName == INST_VIRTUAL_FUNC) {
        methodIdx = 1;
    } else {
        CJC_ABORT();
    }
    return methodIdx;
}

Type* GetExpectedInstType(const GenericType& gType, const Type& extendedType, Type& instType)
{
    if (&extendedType == &gType) {
        return &instType;
    }
    if (extendedType.IsGeneric()) {
        return nullptr;
    }
    auto extendedTypeArgs = extendedType.GetTypeArgs();
    auto instTypeArgs = instType.GetTypeArgs();
    CJC_ASSERT(extendedTypeArgs.size() == instTypeArgs.size());
    for (size_t i = 0; i < extendedTypeArgs.size(); ++i) {
        auto result = GetExpectedInstType(gType, *extendedTypeArgs[i], *instTypeArgs[i]);
        if (result != nullptr) {
            return result;
        }
    }
    return nullptr;
}

static constexpr int OPTION_CTOR_SIZE{2};
static bool IsOptionLike(const AST::EnumDecl& decl)
{
    auto& ctors = decl.constructors;
    if (ctors.size() != OPTION_CTOR_SIZE) {
        return false;
    }
    auto isOptionSome = [](const AST::Decl& cons) {
        if (auto func = DynamicCast<AST::FuncDecl>(&cons)) {
            auto& params = func->funcBody->paramLists[0]->params;
            return params.size() == 1;
        }
        return false;
    };
    return (Is<AST::VarDecl>(ctors[0]) && isOptionSome(*ctors[1])) ||
        (Is<AST::VarDecl>(ctors[1]) && isOptionSome(*ctors[0]));
}
Type::TypeKind GetSelectorType(const AST::EnumDecl& decl)
{
    if (decl.hasEllipsis) {
        return Type::TypeKind::TYPE_UINT32;
    }
    if (IsOptionLike(decl)) {
        return Type::TypeKind::TYPE_BOOLEAN;
    }
    return Type::TypeKind::TYPE_UINT32;
}

bool IsEnumSelectorType(const Type& type)
{
    return type.GetTypeKind() == Type::TypeKind::TYPE_UINT32 ||
        type.GetTypeKind() == Type::TypeKind::TYPE_BOOLEAN;
}

static bool IsOptionLike(const EnumDef& def)
{
    auto ctors = def.GetCtors();
    if (ctors.size() != OPTION_CTOR_SIZE) {
        return false;
    }
    return (ctors[0].funcType->GetNumOfParams() == 0 && ctors[1].funcType->GetNumOfParams() == 1) ||
        (ctors[1].funcType->GetNumOfParams() == 0 && ctors[0].funcType->GetNumOfParams() == 1);
}
Type::TypeKind GetSelectorType(const EnumDef& def)
{
    if (!def.IsExhaustive()) {
        return Type::TypeKind::TYPE_UINT32;
    }
    if (IsOptionLike(def)) {
        return Type::TypeKind::TYPE_BOOLEAN;
    }
    return Type::TypeKind::TYPE_UINT32;
}

std::vector<ClassDef*> GetExtendedInterfaceDefs(const CustomTypeDef& def)
{
    std::vector<ClassDef*> defs;
    for (auto extend : def.GetExtends()) {
        auto extendInterface = extend->GetImplementedInterfaceDefs();
        defs.insert(defs.end(), extendInterface.begin(), extendInterface.end());
    }
    return defs;
}

bool IsExpectedCustomType(const Type& ty, const std::string& packageName, const std::string& defSrcCodeName)
{
    auto customTy = DynamicCast<const CustomType*>(&ty);
    if (customTy == nullptr) {
        return false;
    }
    auto def = customTy->GetCustomTypeDef();
    return def->GetPackageName() == packageName && def->GetSrcCodeIdentifier() == defSrcCodeName;
}

bool IsCoreAny(const CustomTypeDef& def)
{
    return IsExpectedCustomType(*def.GetType(), CORE_PACKAGE_NAME, ANY_NAME);
}

bool IsCoreObject(const CustomTypeDef& def)
{
    return IsExpectedCustomType(*def.GetType(), CORE_PACKAGE_NAME, OBJECT_NAME);
}

bool IsCoreOption(const CustomTypeDef& def)
{
    return IsExpectedCustomType(*def.GetType(), CORE_PACKAGE_NAME, STD_LIB_OPTION);
}

bool IsCoreFutureT(const CustomTypeDef& def)
{
    if (def.TestAttr(Attribute::GENERIC_INSTANTIATED)) {
        return false;
    }
    return IsExpectedCustomType(*def.GetType(), CORE_PACKAGE_NAME, STD_LIB_FUTURE);
}

bool IsClosureConversionEnvClass(const ClassDef& def)
{
    return def.Get<IsAutoEnvClass>();
}

bool IsCapturedClass(const ClassDef& def)
{
    return def.Get<IsCapturedClassInCC>();
}

Function* GetTopLevelFunc(const Value& value)
{
    if (value.IsParameter()) {
        return StaticCast<const Parameter&>(value).GetTopLevelFunc();
    } else if (value.IsLocalVar()) {
        return StaticCast<const LocalVar&>(value).GetTopLevelFunc();
    } else if (value.IsBlock()) {
        return StaticCast<const Block&>(value).GetTopLevelFunc();
    } else if (value.IsBlockGroup()) {
        return StaticCast<const BlockGroup&>(value).GetTopLevelFunc();
    }
    CJC_ABORT();
    return nullptr;
}

void GetVisiableGenericTypes(const Function& value, std::vector<GenericType*>& result)
{
    auto curGenericTypeParams = value.GetGenericTypeParams();
    result.insert(result.begin(), curGenericTypeParams.begin(), curGenericTypeParams.end());
    auto parentDef = value.GetParentCustomTypeDef();
    if (parentDef != nullptr) {
        auto outerGenericTypeParams = parentDef->GetGenericTypeParams();
        result.insert(result.begin(), outerGenericTypeParams.begin(), outerGenericTypeParams.end());
    }
}

void GetVisiableGenericTypes(const LocalVar& value, std::vector<GenericType*>& result)
{
    auto lambda = DynamicCast<Lambda*>(value.GetExpr());
    // lambda's return value will see generic type declared in lambda
    if (lambda != nullptr) {
        auto genericTypeParams = lambda->GetGenericTypeParams();
        result.insert(result.begin(), genericTypeParams.begin(), genericTypeParams.end());
    }
    auto curPos = value.GetExpr()->GetParentBlockGroup();
    CJC_NULLPTR_CHECK(curPos);
    while (curPos->GetOwnerFunc() == nullptr) {
        auto ownedExpr = curPos->GetOwnerExpression();
        if (auto lam = DynamicCast<Lambda>(ownedExpr)) {
            auto genericTypeParams = lam->GetGenericTypeParams();
            result.insert(result.begin(), genericTypeParams.begin(), genericTypeParams.end());
            curPos = lam->GetParentBlockGroup();
        } else {
            curPos = ownedExpr->GetParentBlockGroup();
        }
    }
    CJC_NULLPTR_CHECK(curPos);
    auto ownFunc = curPos->GetOwnerFunc();
    CJC_NULLPTR_CHECK(ownFunc);
    GetVisiableGenericTypes(*ownFunc, result);
}

void GetVisiableGenericTypes(const Parameter& value, std::vector<GenericType*>& result)
{
    if (value.GetTopLevelFunc() != nullptr) {
        GetVisiableGenericTypes(*value.GetTopLevelFunc(), result);
    } else {
        CJC_NULLPTR_CHECK(value.GetOwnerLambda());
        GetVisiableGenericTypes(*value.GetOwnerLambda()->GetResult(), result);
    }
}

void GetVisiableGenericTypes(const BlockGroup& value, std::vector<GenericType*>& result)
{
    if (value.GetOwnerFunc() != nullptr) {
        GetVisiableGenericTypes(*value.GetOwnerFunc(), result);
    } else {
        auto parentLambda = StaticCast<Lambda*>(value.GetOwnerExpression());
        GetVisiableGenericTypes(*parentLambda->GetResult(), result);
    }
}

void GetVisiableGenericTypes(const Block& value, std::vector<GenericType*>& result)
{
    GetVisiableGenericTypes(*value.GetParentBlockGroup(), result);
}

std::vector<GenericType*> GetVisiableGenericTypes(const Value& value)
{
    std::vector<GenericType*> result;
    if (value.IsFunc()) {
        GetVisiableGenericTypes(StaticCast<const Function&>(value), result);
    } else if (value.IsBlock()) {
        GetVisiableGenericTypes(StaticCast<const Block&>(value), result);
    } else if (value.IsBlockGroup()) {
        GetVisiableGenericTypes(StaticCast<const BlockGroup&>(value), result);
    } else if (value.IsParameter()) {
        GetVisiableGenericTypes(StaticCast<const Parameter&>(value), result);
    } else if (value.IsLocalVar()) {
        GetVisiableGenericTypes(StaticCast<const LocalVar&>(value), result);
    }
    return result;
}

const std::vector<Parameter*>& GetFuncParams(const BlockGroup& funcBody)
{
    if (auto func = funcBody.GetOwnerFunc()) {
        return func->GetParams();
    } else {
        auto lambda = StaticCast<Lambda*>(funcBody.GetOwnerExpression());
        return lambda->GetParams();
    }
}

LocalVar* GetReturnValue(const BlockGroup& funcBody)
{
    if (auto func = funcBody.GetOwnerFunc()) {
        return func->GetReturnValue();
    } else {
        auto lambda = StaticCast<Lambda*>(funcBody.GetOwnerExpression());
        return lambda->GetReturnValue();
    }
}

FuncType* GetFuncType(const BlockGroup& funcBody)
{
    if (auto func = funcBody.GetOwnerFunc()) {
        return func->GetFuncType();
    } else {
        auto lambda = StaticCast<Lambda*>(funcBody.GetOwnerExpression());
        return lambda->GetFuncType();
    }
}

bool IsStructOrExtendMethod(const Value& value)
{
    auto func = DynamicCast<const Function*>(&value);
    if (func == nullptr) {
        return false;
    }
    auto declaredParent = func->GetParentCustomTypeDef();
    if (declaredParent == nullptr) {
        return false;
    }
    if (declaredParent->GetCustomKind() == CustomDefKind::TYPE_STRUCT) {
        return true;
    } else if (auto extendDef = DynamicCast<ExtendDef*>(declaredParent); extendDef) {
        if (extendDef->GetExtendedType() != nullptr) {
            return extendDef->GetExtendedType()->IsStruct();
        }
    }
    return false;
}

bool IsConstructor(const Value& value)
{
    if (auto func = DynamicCast<Function>(&value)) {
        return func->IsConstructor();
    }
    return false;
}

Value* GetCastOriginalTarget(const Expression& expr)
{
    if (expr.GetExprKind() == ExprKind::CLASS_STATIC_CAST) {
        return StaticCast<TypeCast*>(&expr)->GetSourceValue();
    }
    if (expr.GetExprKind() == ExprKind::UNBOX_TO_REF) {
        // from struct& -> class&
        return StaticCast<UnBoxToRef*>(&expr)->GetSourceValue();
    }
    if (expr.GetExprKind() == ExprKind::CAST_TO_GENERIC) {
        return StaticCast<CastToGeneric*>(&expr)->GetSourceValue();
    }
    if (expr.GetExprKind() == ExprKind::CAST_TO_CONCRETE) {
        return StaticCast<CastToConcrete*>(&expr)->GetSourceValue();
    }
    if (expr.GetExprKind() == ExprKind::BOX) {
        return StaticCast<Box*>(&expr)->GetSourceValue();
    }
    return nullptr;
}

std::vector<ClassType*> GetSuperTypesRecusively(Type& subType, CHIRBuilder& builder)
{
    std::vector<ClassType*> result;
    if (auto customType = DynamicCast<CustomType*>(&subType)) {
        result = customType->GetSuperTypesRecusively(builder);
    } else if (auto builtinType = DynamicCast<BuiltinType*>(&subType)) {
        result = builtinType->GetSuperTypesRecusively(builder);
    } else if (auto genericType = DynamicCast<GenericType*>(&subType)) {
        for (auto upperBound : genericType->GetUpperBounds()) {
            auto classType = StaticCast<ClassType*>(upperBound->StripAllRefs());
            if (std::find(result.begin(), result.end(), classType) == result.end()) {
                result.emplace_back(classType);
            }
            auto tempParents = GetSuperTypesRecusively(*classType, builder);
            for (auto p : tempParents) {
                if (std::find(result.begin(), result.end(), p) == result.end()) {
                    result.emplace_back(p);
                }
            }
        }
    } else {
        CJC_ABORT();
    }
    return result;
}

bool MeetAutoEnvBase(const Type& subType, const Type& superType)
{
    return subType.IsAutoEnvInstBase() && superType.IsAutoEnvGenericBase() &&
        Cangjie::StaticCast<const ClassType&>(subType).GetClassDef()->GetSuperClassTy() == &superType;
}

bool ParamTypeIsEquivalent(const Type& paramType, const Type& argType)
{
    if (&paramType == &argType) {
        return true;
    }
    // `NothingType` is any type's sub type, so it's equivalent to any type
    if (argType.IsNothing()) {
        return true;
    }
    if (argType.IsBoxRefTypeOf(paramType) || paramType.IsBoxRefTypeOf(argType)) {
        return true;
    }
    return MeetAutoEnvBase(*argType.StripAllRefs(), *paramType.StripAllRefs());
}

ClassType* GetInstParentType(const std::vector<ClassType*>& candidate,
    const Function& callee, const std::vector<Value*>& args, CHIRBuilder& builder)
{
    CJC_ASSERT(!candidate.empty());
    if (candidate.size() == 1) {
        return candidate[0];
    }
    std::unordered_set<ClassDef*> tempDef;
    for (auto p : candidate) {
        tempDef.emplace(p->GetClassDef());
    }
    CJC_ASSERT(tempDef.size() == 1);

    size_t offset = callee.TestAttr(Attribute::STATIC) ? 0 : 1;
    std::vector<Type*> argTypes;
    for (size_t i = offset; i < args.size(); ++i) {
        argTypes.emplace_back(args[i]->GetType());
    }
    auto paramTypes = callee.GetFuncType()->GetParamTypes();
    if (!callee.TestAttr(Attribute::STATIC)) {
        paramTypes.erase(paramTypes.begin());
    }
    CJC_ASSERT(argTypes.size() == paramTypes.size());
    for (auto p : candidate) {
        auto [ret, instMap] = p->GetClassDef()->GetType()->CalculateGenericTyMapping(*p);
        CJC_ASSERT(ret);
        bool argTypeMatched = true;
        for (size_t i = 0; i < paramTypes.size(); ++i) {
            auto instType = ReplaceRawGenericArgType(*paramTypes[i], instMap, builder);
            if (!ParamTypeIsEquivalent(*instType, *argTypes[i])) {
                argTypeMatched = false;
                break;
            }
        }
        if (argTypeMatched) {
            return p;
        }
    }
    CJC_ABORT();
    return nullptr;
}

Type* GetInstParentCustomTyOfCallee(
    const Value& value, const std::vector<Value*>& args, const Type* thisType, CHIRBuilder& builder)
{
    auto callee = DynamicCast<Function*>(&value);
    if (callee == nullptr) {
        return nullptr;  // call a value
    }
    if (!callee->IsMemberFunc()) {
        return nullptr; // global function
    }

    auto calleeParentDef = callee->GetParentCustomTypeDef();
    CJC_NULLPTR_CHECK(calleeParentDef);
    if (thisType == nullptr) {
        return calleeParentDef->GetType(); // call a member method with implicit `this`
    }
    
    if (!calleeParentDef->GetType()->IsBuiltinType() && calleeParentDef->IsExtend()) {
        calleeParentDef = StaticCast<CustomType*>(calleeParentDef->GetType())->GetCustomTypeDef();
    }
    auto derefThisType = thisType->StripAllRefs()->GetDataType(builder);
    // `thisType` is sub class, `calleeParentDef` is parent class, a CustomType can't inherit BuiltinType
    CJC_ASSERT(!(derefThisType->IsCustomType() && calleeParentDef->GetType()->IsBuiltinType()));
    auto typeAndDefIsEquivalent = [](const CustomType& type, const CustomTypeDef& def) {
        /**
         * 1. def equals def, maybe `def` is generic, `type` is instantiated
         * 2. type equals type, maybe `def` is instantiated
         */
        return type.GetCustomTypeDef() == &def || &type == def.GetType();
    };
    if (auto customType = DynamicCast<CustomType*>(derefThisType); customType &&
        typeAndDefIsEquivalent(*customType, *calleeParentDef)) {
        /**
         * 1. a function declared in generic custom type def, is called by instantiated custom type
         *  class A<T> {
         *      func foo() {}
         *  }
         *  A<Bool>.foo()  // `thisType` is A<Bool>, `foo`'s parent def is A<T>
         *
         * 2. a function declared in instantiated custom type def, is called by instantiated custom type
         *  class A<T> {
         *      func foo() {}
         *  }
         *  class A_Bool {  // A<T> is instantiated by Bool
         *      func foo_Bool() {}
         *  }
         *  A<Bool>.foo_Bool()  // `thisType` is A<Bool>, `foo`'s parent def is A_Bool
         */
        return derefThisType;
    } else if (auto builtinType = DynamicCast<BuiltinType*>(derefThisType);
        builtinType && builtinType->IsSameTypeKind(*calleeParentDef->GetType())) {
        // we should compare type pointer, but CPointer<T> is generic type, so we have to compare type kind
        return derefThisType;
    } else if (auto genericType = DynamicCast<GenericType*>(derefThisType)) {
        /**
         * `thisType` is a generic type parameter, find parent type from its upper bounds.
         *  interface I {
         *      func foo() {}
         *  }
         *  func goo<T>(a: T) where T <: I {
         *      a.foo()  // `thisType` is Generic-T, `foo`'s parent def is I, parent type is I
         *  }
         *
         *  interface I<U> {
         *      func foo() {}
         *  }
         *  func goo<T>(a: T) where T <: I<Bool> {
         *      a.foo()  // `thisType` is Generic-T, parent type is I<Bool>
         *  }
         *
         *  interface I<U> {
         *      func foo(a: U) {}
         *  }
         *  func goo<T>(a: T) where T <: I<Bool> & I<Int64> {
         *      a.foo(1)  // need to pick I<Int64> by argument types
         *  }
         */
        CJC_ASSERT(!genericType->GetUpperBounds().empty());
        auto parentTypes = GetSuperTypesRecusively(*genericType, builder);
        std::vector<ClassType*> matchedTypes;
        for (auto pType : parentTypes) {
            if (typeAndDefIsEquivalent(*pType, *calleeParentDef)) {
                matchedTypes.emplace_back(pType);
            }
        }
        CJC_ASSERT(!matchedTypes.empty());
        return GetInstParentType(matchedTypes, *callee, args, builder);
    } else {
        /**
         * a function declared in parent def, but called by sub type, then we need to compute instantiated parent type
         * 1. a function declared in generic custom type def, is called by instantiated sub custom type
         *  interface A<T> {
         *      func foo() {}
         *  }
         *  class B<T> <: A<T> {}
         *  B<Bool>.foo()  // `thisType` is B<Bool>, `foo`'s parent def is A<T>, then parent type is A<Bool>
         *
         * 2. a function declared in instantiated custom type def, is called by instantiated sub custom type
         *  interface A<T> {
         *      func foo() {}
         *  }
         *  class B<T> <: A<T> {}
         *  interface A_Bool {
         *      func foo_Bool() {}
         *  }
         *  class B_Bool <: A_Bool {}
         *  B<Bool>.foo_Bool()  // `thisType` is B<Bool>, `foo`'s parent def is A_Bool, then parent type is A<Bool>
         *
         * 3. sub class inherit the same parent class more than once with different instantiated type
         *  interface A<T> {
         *      func foo(a: T) {}
         *  }
         *  class B <: A<Bool> & A<Int64> {}
         *  B().foo(1)  // `thisType` is B, `foo`'s parent def is A<T>, then parent type is A<Int64>
         */
        auto parentTypes = GetSuperTypesRecusively(*derefThisType, builder);
        std::vector<ClassType*> matchedTypes;
        for (auto pType : parentTypes) {
            if (typeAndDefIsEquivalent(*pType, *calleeParentDef)) {
                matchedTypes.emplace_back(pType);
            }
        }
        return GetInstParentType(matchedTypes, *callee, args, builder);
    }
}

std::vector<VTableSearchRes> GetFuncIndexInVTable(Type& root, const FuncCallType& funcCallType, CHIRBuilder& builder)
{
    std::vector<VTableSearchRes> result;
    if (auto genericTy = DynamicCast<GenericType*>(&root)) {
        auto& upperBounds = genericTy->GetUpperBounds();
        CJC_ASSERT(!upperBounds.empty());
        for (auto upperBound : upperBounds) {
            ClassType* upperClassType = StaticCast<ClassType*>(StaticCast<RefType*>(upperBound)->GetBaseType());
            result = GetFuncIndexInVTable(*upperClassType, funcCallType, builder);
            if (!result.empty()) {
                break;
            }
        }
    } else if (auto classTy = DynamicCast<CustomType*>(&root)) {
        result = classTy->GetFuncIndexInVTable(funcCallType, builder);
    } else {
        std::unordered_map<const GenericType*, Type*> empty;
        auto extendDefs = root.GetExtends(&builder);
        CJC_ASSERT(!extendDefs.empty());
        for (auto ex : extendDefs) {
            result = ex->GetFuncIndexInVTable(funcCallType, empty, builder);
            if (!result.empty()) {
                break;
            }
        }
    }
    return result;
}

BuiltinType* GetBuiltinTypeWithVTable(BuiltinType& type, CHIRBuilder& builder)
{
    if (type.IsCPointer()) {
        return builder.GetType<CPointerType>(builder.GetUnitTy());
    }
    return &type;
}

Type* GetInstSubType(Type& genericSubType, const ClassType& instParentType, CHIRBuilder& builder)
{
    if (!genericSubType.IsGenericRelated()) {
        return &genericSubType;
    }
    if (&genericSubType == &instParentType) {
        return &genericSubType;
    }
    auto [res, replaceTable] = genericSubType.CalculateGenericTyMapping(instParentType);
    if (!res) {
        for (auto p : genericSubType.GetSuperTypesRecusively(builder)) {
            std::tie(res, replaceTable) = p->CalculateGenericTyMapping(instParentType);
            if (res) {
                break;
            }
        }
    }
    CJC_ASSERT(res);
    return ReplaceRawGenericArgType(genericSubType, replaceTable, builder);
}

bool TypeIsMatched(const Type& type1, const Type& type2)
{
    if (type1.GetTypeKind() != type2.GetTypeKind()) {
        return false;
    }
    auto typeArgs1 = type1.GetTypeArgs();
    auto typeArgs2 = type2.GetTypeArgs();
    if (typeArgs1.size() != typeArgs2.size()) {
        return false;
    }
    for (size_t i = 0; i < typeArgs1.size(); ++i) {
        if (!TypeIsMatched(*typeArgs1[i], *typeArgs2[i])) {
            return false;
        }
    }
    return true;
}

bool VirMethodTypeIsMatched(const FuncType& type1, const FuncType& type2)
{
    auto type1ParamTypes = type1.GetParamTypes();
    auto type2ParamTypes = type2.GetParamTypes();
    if (type1ParamTypes.size() != type2ParamTypes.size()) {
        return false;
    }
    for (size_t i = 0; i < type1ParamTypes.size(); ++i) {
        if (!VirMethodParamTypeIsMatched(*type1ParamTypes[i], *type2ParamTypes[i])) {
            return false;
        }
    }
    return VirMethodReturnTypeIsMatched(*type1.GetReturnType(), *type2.GetReturnType());
}

bool VirMethodParamTypeIsMatched(const Type& type1, const Type& type2)
{
    // FuncType will be converted to Class-AutoEnv&, so we can treat it as class&
    if ((type1.IsGeneric() || type1.IsRef() || type1.IsCJFunc()) &&
        (type2.IsGeneric() || type2.IsRef() || type2.IsCJFunc())) {
        return true;
    } else {
        return TypeIsMatched(type1, type2);
    }
}

bool VirMethodReturnTypeIsMatched(const Type& type1, const Type& type2)
{
    if (type1.IsGeneric() && type2.IsGeneric()) {
        return true;
    }
    // FuncType will be converted to Class-AutoEnv&, so we can treat it as class&
    // in fact, there can't be ref type in parent virtual method, but a func type in child virtual method
    // but we don't care about this kind of case here, let ir checker do
    if ((type1.IsRef() || type1.IsCJFunc()) && (type2.IsRef() || type2.IsCJFunc())) {
        return true;
    }
    return TypeIsMatched(type1, type2);
}

Type* RemoveBoxTypeShellIfNeed(Type& type)
{
    if (!type.IsRef()) {
        return &type;
    }
    auto baseType = StaticCast<RefType&>(type).GetBaseType();
    if (!baseType->IsBox()) {
        return &type;
    }
    return StaticCast<BoxType*>(baseType)->GetBaseType();
}

Type* CreateBoxRefTypeIfNeed(Type& baseType, CHIRBuilder& builder)
{
    if (baseType.IsRef()) {
        return &baseType;
    }
    return builder.GetType<RefType>(builder.GetType<BoxType>(&baseType));
}

Type* GetInstParentType(Type& instSubType, Type& genericParentType, CHIRBuilder& builder)
{
    if (!genericParentType.IsGenericRelated()) {
        return &genericParentType;
    }
    if (&instSubType == &genericParentType) {
        return &genericParentType;
    }
    auto parentDerefType = genericParentType.StripAllRefs();
    auto [res, replaceTable] = parentDerefType->CalculateGenericTyMapping(instSubType);
    if (!res) {
        for (auto p : GetSuperTypesRecusively(instSubType, builder)) {
            std::tie(res, replaceTable) = parentDerefType->CalculateGenericTyMapping(*p);
            if (res) {
                break;
            }
        }
    }
    CJC_ASSERT(res);
    return ReplaceRawGenericArgType(genericParentType, replaceTable, builder);
}

bool ReturnTypeShouldBeVoid(const Function& func)
{
    // 1. global var init function
    // 2. finalizer
    // 3. constructor, not include static constructor
    return func.IsGVInit() || func.IsFinalizer() || (func.IsConstructor() && !func.TestAttr(Attribute::STATIC));
}

uint64_t GetRefDims(const Type& type)
{
    if (!type.IsRef()) {
        return 0;
    }
    uint64_t dims = 1;
    auto baseType = StaticCast<RefType&>(type).GetBaseType();
    while (baseType->IsRef()) {
        dims++;
        baseType = StaticCast<RefType&>(*baseType).GetBaseType();
    }
    return dims;
}

bool IsSTDFunction(const Function& func)
{
    return func.GetPackageName().substr(0, strlen(STD_PACKAGE_PREFIX)) == STD_PACKAGE_PREFIX;
}

namespace {
const std::unordered_map<UnaryExprKind, std::string>& UnaryExprKindToLiteralMap()
{
    static const std::unordered_map<UnaryExprKind, std::string> MAP = {
        {UnaryExprKind::NEG, "-"},
        {UnaryExprKind::NOT, "!"},
        {UnaryExprKind::BITNOT, "~"},
    };
    return MAP;
}

const std::unordered_map<BinaryExprKind, std::string>& BinaryExprKindToLiteralMap()
{
    static const std::unordered_map<BinaryExprKind, std::string> MAP = {
        {BinaryExprKind::ADD, "+"},
        {BinaryExprKind::SUB, "-"},
        {BinaryExprKind::MUL, "*"},
        {BinaryExprKind::DIV, "/"},
        {BinaryExprKind::MOD, "%"},
        {BinaryExprKind::EXP, "**"},
        {BinaryExprKind::LSHIFT, "<<"},
        {BinaryExprKind::RSHIFT, ">>"},
        {BinaryExprKind::BITAND, "&"},
        {BinaryExprKind::BITOR, "|"},
        {BinaryExprKind::BITXOR, "^"},
        {BinaryExprKind::LT, "<"},
        {BinaryExprKind::GT, ">"},
        {BinaryExprKind::LE, "<="},
        {BinaryExprKind::GE, ">="},
        {BinaryExprKind::EQUAL, "=="},
        {BinaryExprKind::NOTEQUAL, "!="},
        {BinaryExprKind::AND, "&&"},
        {BinaryExprKind::OR, "||"},
    };
    return MAP;
}
} // namespace

std::string GetUnaryExprKindLiteral(UnaryExprKind kind)
{
    auto it = UnaryExprKindToLiteralMap().find(kind);
    CJC_ASSERT(it != UnaryExprKindToLiteralMap().end());
    return it->second;
}

std::string GetBinaryExprKindLiteral(BinaryExprKind kind)
{
    auto it = BinaryExprKindToLiteralMap().find(kind);
    CJC_ASSERT(it != BinaryExprKindToLiteralMap().end());
    return it->second;
}

std::vector<Expression*> GetNonDebugUsers(const Value& val)
{
    std::vector<Expression*> res;
    for (auto expr: val.GetUsers()) {
        if (expr->GetExprKind() != CHIR::ExprKind::DEBUGEXPR) {
            res.emplace_back(expr);
        }
    }
    return res;
}

Function* GetCalleeInSrcParentType(
    Function& callee, const std::string& methodName, std::optional<size_t> expectedOffset)
{
    auto def = callee.GetParentCustomTypeDef();
    CJC_NULLPTR_CHECK(def);
    ClassDef* srcParentDef = nullptr;
    size_t offset = 0;
    for (auto& typeVtable : def->GetDefVTable().GetTypeVTables()) {
        auto virtualMethods = typeVtable.GetVirtualMethods();
        for (size_t i = 0; i < virtualMethods.size(); ++i) {
            auto& vtableItem = virtualMethods[i];
            if (vtableItem.GetVirtualMethod() == &callee && vtableItem.GetMethodName() == methodName &&
                (!expectedOffset.has_value() || i == expectedOffset.value())) {
                srcParentDef = typeVtable.GetSrcParentType()->GetClassDef();
                offset = i;
                break;
            }
        }
    }
    CJC_NULLPTR_CHECK(srcParentDef);
    if (def->IsClass() && srcParentDef == StaticCast<ClassType*>(def->GetType())->GetClassDef()) {
        return &callee;
    }
    auto srcParentType = StaticCast<ClassType*>(srcParentDef->GetType());
    const auto& virtualMethods =
        srcParentDef->GetDefVTable().GetExpectedTypeVTable(*srcParentType).GetVirtualMethods();
    CJC_ASSERT(offset < virtualMethods.size());
    return virtualMethods[offset].GetVirtualMethod();
}

void AddTypeCastForReturnVal(Expression& expr, Type& expectedTy, CHIRBuilder& builder)
{
    CJC_ASSERT(Is<FuncCall>(&expr));
    if (expr.GetResult()->GetType() == &expectedTy) {
        return;
    }
    if (expr.IsTerminator()) {
        for (auto user : expr.GetResult()->GetUsers()) {
            auto [typecast, newExprs] = TypeCastOrBoxIfNeeded(
                *expr.GetResult(), expectedTy, builder, *user->GetParentBlock());
            for (auto newExpr : newExprs) {
                newExpr->MoveBefore(user);
            }
            user->ReplaceOperand(expr.GetResult(), typecast);
        }
    } else {
        auto [typecast, newExprs] = TypeCastOrBoxIfNeeded(
            *expr.GetResult(), expectedTy, builder, *expr.GetParentBlock());
        Expression* insertAfter = &expr;
        for (auto newExpr : newExprs) {
            newExpr->MoveAfter(insertAfter);
            insertAfter = newExpr;
        }
        for (auto user : expr.GetResult()->GetUsers()) {
            if (std::find(newExprs.begin(), newExprs.end(), user) != newExprs.end()) {
                continue;
            }
            user->ReplaceOperand(expr.GetResult(), typecast);
        }
    }
}

bool LambdaIsUnused(const Lambda& lambda)
{
    auto users = lambda.GetResult()->GetUsers();
    bool isUnused = true;
    auto isInLambdaBody = [&lambda](const Expression& expr) {
        auto group = expr.GetParentBlockGroup();
        while (true) {
            if (group == lambda.GetBody()) {
                return true;
            }
            if (auto owner = group->GetOwnerExpression()) {
                group = owner->GetParentBlockGroup();
            } else {
                // meet a func body, quit
                break;
            }
        }
        return false;
    };
    for (auto user : users) {
        if (user->GetExprKind() == ExprKind::DEBUGEXPR || isInLambdaBody(*user)) {
            continue;
        }
        isUnused = false;
        break;
    }
    return isUnused;
}
} // namespace Cangjie::CHIR
