// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "cangjie/CHIR/AST2CHIR/AST2CHIRChecker.h"

#include "cangjie/CHIR/AST2CHIR/Utils.h"
#include "cangjie/CHIR/IR/Value/Value.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/Utils/ProfileRecorder.h"

using namespace Cangjie;
using namespace CHIR;

namespace {
void Errorln(const std::string& info)
{
    std::cerr << "ast2chir checker error: " << info << std::endl;
}

bool CheckPrimitiveType(AST::ModalTy astTy, const Type& chirTy)
{
    const std::map<Type::TypeKind, AST::TypeKind> chir2astTy = {{Type::TypeKind::TYPE_INT8, AST::TypeKind::TYPE_INT8},
        {Type::TypeKind::TYPE_INT16, AST::TypeKind::TYPE_INT16},
        {Type::TypeKind::TYPE_INT32, AST::TypeKind::TYPE_INT32},
        {Type::TypeKind::TYPE_INT64, AST::TypeKind::TYPE_INT64},
        {Type::TypeKind::TYPE_INT_NATIVE, AST::TypeKind::TYPE_INT_NATIVE},
        {Type::TypeKind::TYPE_UINT8, AST::TypeKind::TYPE_UINT8},
        {Type::TypeKind::TYPE_UINT16, AST::TypeKind::TYPE_UINT16},
        {Type::TypeKind::TYPE_UINT32, AST::TypeKind::TYPE_UINT32},
        {Type::TypeKind::TYPE_UINT64, AST::TypeKind::TYPE_UINT64},
        {Type::TypeKind::TYPE_UINT_NATIVE, AST::TypeKind::TYPE_UINT_NATIVE},
        {Type::TypeKind::TYPE_FLOAT16, AST::TypeKind::TYPE_FLOAT16},
        {Type::TypeKind::TYPE_FLOAT32, AST::TypeKind::TYPE_FLOAT32},
        {Type::TypeKind::TYPE_FLOAT64, AST::TypeKind::TYPE_FLOAT64},
        {Type::TypeKind::TYPE_RUNE, AST::TypeKind::TYPE_RUNE},
        {Type::TypeKind::TYPE_BOOLEAN, AST::TypeKind::TYPE_BOOLEAN},
        {Type::TypeKind::TYPE_UNIT, AST::TypeKind::TYPE_UNIT},
        {Type::TypeKind::TYPE_NOTHING, AST::TypeKind::TYPE_NOTHING}};
    if (chir2astTy.count(chirTy.GetTypeKind()) == 0) {
        InternalError("unsupported type kind");
    }
    return chir2astTy.at(chirTy.GetTypeKind()) == astTy.Kind();
}

bool CheckType(AST::ModalTy astTy, const Type& chirTy);

bool CheckTypeArgs(AST::ModalTy astTy, const Type& chirTy)
{
    auto astTyArgs = astTy->typeArgs;
    auto chirTyArgs = chirTy.GetTypeArgs();
    if (astTyArgs.size() != chirTyArgs.size()) {
        return false;
    }
    for (size_t i = 0; i < astTyArgs.size(); ++i) {
        if (!CheckType(astTyArgs[i], *chirTyArgs[i])) {
            return false;
        }
    }
    return true;
}

bool CheckTupleType(AST::ModalTy astTy, const Type& chirTy)
{
    auto astTyArgs = astTy->typeArgs;
    auto chirTyArgs = chirTy.GetTypeArgs();
    if (astTyArgs.size() != chirTyArgs.size()) {
        return false;
    }
    for (size_t loop = 0; loop < astTyArgs.size(); loop++) {
        if (!CheckType(astTyArgs[loop], *chirTyArgs[loop])) {
            return false;
        }
    }
    return true;
}

bool CheckFuncType(AST::ModalTy astTy, const Type& chirTy)
{
    auto astTyArgs = astTy->typeArgs;
    auto chirTyArgs = chirTy.GetTypeArgs();
    if (astTyArgs.size() != chirTyArgs.size()) {
        return false;
    }
    for (size_t loop = 0; loop < astTyArgs.size(); loop++) {
        if (!CheckType(astTyArgs[loop], *chirTyArgs[loop])) {
            return false;
        }
    }
    return true;
}

bool CheckMethodType(AST::ModalTy astTy, const Type& chirTy)
{
    auto astTyArgs = astTy->typeArgs;
    auto chirTyArgs = chirTy.GetTypeArgs();
    if (astTyArgs.size() + 1 != chirTyArgs.size()) {
        return false;
    }
    for (size_t loop = 0; loop < astTyArgs.size(); loop++) {
        if (!CheckType(astTyArgs[loop], *chirTyArgs[loop + 1])) {
            return false;
        }
    }
    return true;
}

// Method variant: chir args are [this, params..., ret], ast args are [params..., ret].
bool CheckMethodTypeSameParams(const AST::ModalTy astTy, const Type& chirTy)
{
    auto astTyArgs = astTy->typeArgs;
    auto chirTyArgs = chirTy.GetTypeArgs();
    if (astTyArgs.empty() || astTyArgs.size() + 1 != chirTyArgs.size()) {
        return false;
    }
    for (size_t loop = 0; loop + 1 < astTyArgs.size(); loop++) {
        if (!CheckType(astTyArgs[loop], *chirTyArgs[loop + 1])) {
            return false;
        }
    }
    return true;
}

// Compare parameter types only, ignoring the trailing return type.
bool CheckFuncTypeSameParams(const AST::ModalTy astTy, const Type& chirTy)
{
    auto astTyArgs = astTy->typeArgs;
    auto chirTyArgs = chirTy.GetTypeArgs();
    if (astTyArgs.empty() || astTyArgs.size() != chirTyArgs.size()) {
        return false;
    }
    for (size_t loop = 0; loop + 1 < astTyArgs.size(); loop++) {
        if (!CheckType(astTyArgs[loop], *chirTyArgs[loop])) {
            return false;
        }
    }
    return true;
}

bool CheckStructType(AST::ModalTy astTy, const Type& chirTy)
{
    if (!astTy->IsStruct()) {
        return false;
    }
    auto astStruct = StaticCast<const AST::StructTy&>(*astTy).declPtr;
    auto chirStruct = StaticCast<const StructType&>(chirTy).GetStructDef();
    if (astStruct->mangledName != chirStruct->GetIdentifierWithoutPrefix()) {
        return false;
    }
    return CheckTypeArgs(astTy, chirTy);
}

bool CheckClassType(AST::ModalTy astTy, const Type& chirTy)
{
    if (!astTy->IsClass()) {
        return false;
    }
    auto astClass = StaticCast<const AST::ClassTy&>(*astTy).declPtr;
    auto chirClass = StaticCast<const ClassType&>(chirTy).GetClassDef();
    if (astClass->mangledName != chirClass->GetIdentifierWithoutPrefix()) {
        return false;
    }
    return CheckTypeArgs(astTy, chirTy);
}

bool CheckInterfaceType(AST::ModalTy astTy, const Type& chirTy)
{
    if (!astTy->IsInterface()) {
        return false;
    }
    auto astClass = StaticCast<const AST::InterfaceTy&>(*astTy).declPtr;
    auto chirClass = StaticCast<const ClassType&>(chirTy).GetClassDef();
    if (astClass->mangledName != chirClass->GetIdentifierWithoutPrefix()) {
        return false;
    }
    return CheckTypeArgs(astTy, chirTy);
}

bool CheckEnumType(AST::ModalTy astTy, const Type& chirTy)
{
    if (!astTy->IsEnum()) {
        return false;
    }
    auto astEnum = StaticCast<const AST::EnumTy&>(*astTy).declPtr;
    auto chirEnum = StaticCast<const EnumType&>(chirTy).GetEnumDef();
    if (astEnum->mangledName != chirEnum->GetIdentifierWithoutPrefix()) {
        return false;
    }
    return CheckTypeArgs(astTy, chirTy);
}

bool CheckRawArrayType(AST::ModalTy astTy, const Type& chirTy)
{
    if (!astTy->IsArray()) {
        return false;
    }
    auto astArray = StaticCast<const AST::ArrayTy&>(*astTy);
    auto& chirArray = StaticCast<const RawArrayType&>(chirTy);
    return astArray.dims == chirArray.GetDims() && CheckType(astTy->typeArgs[0], *chirTy.GetTypeArgs()[0]);
}

bool CheckVArrayType(AST::ModalTy astTy, const Type& chirTy)
{
    if (astTy->kind != AST::TypeKind::TYPE_VARRAY) {
        return false;
    }
    auto astArray = StaticCast<const AST::VArrayTy&>(*astTy);
    auto& chirArray = StaticCast<const VArrayType&>(chirTy);
    return astArray.size == chirArray.GetSize() && CheckType(astTy->typeArgs[0], *chirTy.GetTypeArgs()[0]);
}

bool CheckCPointerType(AST::ModalTy astTy, const Type& chirTy)
{
    if (!astTy->IsPointer()) {
        return false;
    }
    return CheckType(astTy->typeArgs[0], *chirTy.GetTypeArgs()[0]);
}

bool CheckType(AST::ModalTy astTy, const Type& chirTy)
{
    if (chirTy.IsRef()) {
        return CheckType(astTy, *chirTy.StripAllRefs());
    }
    if (ASTModal2CHIRModal(astTy.Mode()) != chirTy.GetModalInfo()) {
        return false;
    }
    if (chirTy.IsPrimitive()) {
        return CheckPrimitiveType(astTy, chirTy);
    } else if (chirTy.IsTuple()) {
        return CheckTupleType(astTy, chirTy);
    } else if (chirTy.IsFunc()) {
        return CheckFuncType(astTy, chirTy);
    } else if (chirTy.IsStruct()) {
        return CheckStructType(astTy, chirTy);
    } else if (chirTy.IsClass()) {
        if (StaticCast<const ClassType&>(chirTy).GetClassDef()->IsClass()) {
            return CheckClassType(astTy, chirTy);
        } else {
            return CheckInterfaceType(astTy, chirTy);
        }
    } else if (chirTy.IsEnum()) {
        return CheckEnumType(astTy, chirTy);
    } else if (chirTy.IsRawArray()) {
        return CheckRawArrayType(astTy, chirTy);
    } else if (chirTy.IsVArray()) {
        return CheckVArrayType(astTy, chirTy);
    } else if (chirTy.IsCPointer()) {
        return CheckCPointerType(astTy, chirTy);
    } else if (chirTy.IsCString()) {
        return astTy->IsCString();
    }
    return true;
}

bool CheckClass(const AST::ClassDecl& decl, const ClassDef& classDef)
{
    if (!classDef.IsClass()) {
        Errorln(classDef.GetIdentifier() + " is expected to be a classDef.");
        return false;
    }
    AST::ClassTy* astSupClsTy = nullptr;
    for (auto& super : decl.inheritedTypes) {
        if (super->TyKind() == AST::TypeKind::TYPE_CLASS) {
            astSupClsTy = StaticCast<AST::ClassTy>(super->DataTy());
        }
    }
    auto chirSupClsTy = classDef.GetSuperClassTy();
    // check super class type
    if (astSupClsTy != nullptr && chirSupClsTy != nullptr) {
        if (!CheckType(AST::ModalTy(astSupClsTy), *chirSupClsTy)) {
            Errorln(classDef.GetIdentifier() + " set wrong super class.");
            return false;
        }
    } else if (astSupClsTy != nullptr) {
        Errorln(classDef.GetIdentifier() + " not set super class.");
        return false;
    } else if (chirSupClsTy != nullptr) {
        Errorln(classDef.GetIdentifier() + " set redundant super class.");
        return false;
    }
    return true;
}

bool CheckInterface(const ClassDef& chirNode)
{
    if (!chirNode.IsInterface()) {
        Errorln(chirNode.GetIdentifier() + " is expected to be a interfaceDef.");
        return false;
    }
    return true;
}

const CustomTypeDef* GetParentCustomTypeDef(const Value& value)
{
    if (auto func = DynamicCast<Function>(&value)) {
        return func->GetParentCustomTypeDef();
    } else if (auto var = DynamicCast<GlobalVar>(&value)) {
        return var->GetParentCustomTypeDef();
    }
    return nullptr;
}

bool CheckInheritDeclGlobalMember(
    const AST::Decl& decl, const CustomTypeDef& chirNode, const AST2CHIRNodeMap<Value>& globalCache)
{
    if (IsUnusedImportedDecl(decl)) {
        return true;
    }
    auto chirCache = globalCache.TryGet(decl);
    if (chirCache == nullptr && decl.TestAttr(AST::Attribute::COMMON)) {
        return true;
    }
    if (chirCache == nullptr) {
        Errorln("not find " + decl.mangledName + " translator in " + chirNode.GetIdentifier() + ".");
        return false;
    }
    // skip checking temporarily
    if (decl.IsConst() && decl.TestAttr(AST::Attribute::IMPORTED)) {
        return true;
    }
    // check chir node have a right declaredParent
    auto funcDecl = DynamicCast<const AST::FuncDecl*>(&decl);
    if (funcDecl == nullptr || !IsStaticInit(*funcDecl)) {
        if (auto def = GetParentCustomTypeDef(*chirCache); def != &chirNode) {
            Errorln("not find " + chirCache->GetIdentifier() + " in " + chirNode.GetIdentifier() + ".");
            return false;
        }
    }
    // member func
    if (decl.astKind == AST::ASTKind::FUNC_DECL) {
        if (StaticCast<const AST::FuncDecl&>(decl).TestAttr(AST::Attribute::CONSTRUCTOR) ||
            StaticCast<const AST::FuncDecl&>(decl).IsFinalizer()) {
            return true;
        }
        // `specific` member function's return type may refine the `common` one (covariant return).
        // CHIR keeps the origin (common) type in the deserialized node while the AST type is the
        // refined one, so a return-type-only difference is not an error. Parameters must still match.
        bool specificOverCommon =
            decl.TestAttr(Cangjie::AST::Attribute::SPECIFIC) && chirCache->TestAttr(Attribute::DESERIALIZED);
        if (!decl.TestAttr(Cangjie::AST::Attribute::STATIC)) {
            bool ok = CheckMethodType(decl.GetTy(), *chirCache->GetType());
            if (!ok && specificOverCommon) {
                ok = CheckMethodTypeSameParams(decl.GetTy(), *chirCache->GetType());
            }
            if (!ok) {
                Errorln(chirCache->GetIdentifier() + " is expected to be promoted " +
                    Cangjie::AST::Ty::ToString(decl.DataTy()) + ".");
                return false;
            }
        } else {
            bool ok = CheckFuncType(decl.GetTy(), *chirCache->GetType());
            if (!ok && specificOverCommon) {
                ok = CheckFuncTypeSameParams(decl.GetTy(), *chirCache->GetType());
            }
            if (!ok) {
                Errorln(chirCache->GetIdentifier() + " is expected to be promoted " +
                    Cangjie::AST::Ty::ToString(decl.DataTy()) + ".");
                return false;
            }
        }
    }
    return true;
}

bool CheckLocalVar(const AST::Decl& decl, const CustomTypeDef& chirNode)
{
    auto localVars = chirNode.GetAllInstanceVars();
    if (chirNode.GetCustomKind() == CustomDefKind::TYPE_CLASS) {
        auto& classDef = static_cast<const ClassDef&>(chirNode);
        localVars = classDef.GetDirectInstanceVars();
    }
    for (auto& it : localVars) {
        if (it.name != decl.identifier.Val()) {
            continue;
        }
        if (!DynamicCast<AST::RefEnumTy*>(decl.DataTy()) && !CheckType(decl.GetTy(), *it.type)) {
            Errorln(it.name + " is expected to be " + AST::Ty::ToString(decl.DataTy()) + " in " +
                chirNode.GetIdentifier() + ".");
            return false;
        }
        return true;
    }
    Errorln("not find local var " + decl.mangledName + " in " + chirNode.GetIdentifier() + ".");
    return false;
}

bool CheckInheritDeclMembers(
    const AST::InheritableDecl& decl, const CustomTypeDef& chirNode, const AST2CHIRNodeMap<Value>& globalCache)
{
    auto ret = true;
    for (auto& it : decl.GetMemberDecls()) {
        // All of call to JArray constructors will be desugared, so we can skip the useless constructor member directly.
        if (it->TestAttr(AST::Attribute::GENERIC)) {
            continue;
        }
        // local member var not have a real node
        if (it->astKind == AST::ASTKind::VAR_DECL && !it->TestAttr(AST::Attribute::STATIC)) {
            ret = CheckLocalVar(*it, chirNode) && ret;
            continue;
        }
        // primary ctor not have a cache
        if (it->astKind == AST::ASTKind::PRIMARY_CTOR_DECL) {
            continue;
        }
        if (it->astKind == AST::ASTKind::PROP_DECL) {
            auto& propDecl = StaticCast<AST::PropDecl&>(*it);
            for (auto& itp : propDecl.getters) {
                ret = CheckInheritDeclGlobalMember(*itp, chirNode, globalCache) && ret;
            }
            for (auto& itp : propDecl.setters) {
                ret = CheckInheritDeclGlobalMember(*itp, chirNode, globalCache) && ret;
            }
            continue;
        }
        // other all need a real node, contain method and static var.
        ret = CheckInheritDeclGlobalMember(*it, chirNode, globalCache) && ret;
    }
    return ret;
}

bool CheckClassLike(
    const AST::ClassLikeDecl& decl, const CustomTypeDef& chirNode, const AST2CHIRNodeMap<Value>& globalCache)
{
    if (chirNode.GetCustomKind() != CustomDefKind::TYPE_CLASS) {
        Errorln(chirNode.GetIdentifier() + " is expected to be a classDef/interfaceDef.");
        return false;
    }
    auto ret = true;
    auto& classDef = static_cast<const ClassDef&>(chirNode);
    // check super interface same
    auto astSupInter = decl.GetSuperInterfaceTys();
    auto chirSupClsInter = classDef.GetImplementedInterfaceDefs();
    if (astSupInter.size() != chirSupClsInter.size()) {
        Errorln(chirNode.GetIdentifier() + " set wrong super interfaces.");
        ret = false;
    }

    if (decl.astKind == AST::ASTKind::CLASS_DECL) {
        ret = CheckClass(static_cast<const AST::ClassDecl&>(decl), classDef) && ret;
    } else {
        ret = CheckInterface(classDef) && ret;
    }
    return CheckInheritDeclMembers(decl, chirNode, globalCache) && ret;
}

bool CheckEnum(const AST::EnumDecl& decl, const CustomTypeDef& chirNode, const AST2CHIRNodeMap<Value>& globalCache)
{
    if (chirNode.GetCustomKind() != CustomDefKind::TYPE_ENUM) {
        Errorln(chirNode.GetIdentifier() + " is expected to be a enumDef.");
        return false;
    }
    return CheckInheritDeclMembers(decl, chirNode, globalCache);
}

bool CheckStruct(const AST::StructDecl& decl, const CustomTypeDef& chirNode, const AST2CHIRNodeMap<Value>& globalCache)
{
    if (chirNode.GetCustomKind() != CustomDefKind::TYPE_STRUCT) {
        Errorln(chirNode.GetIdentifier() + " is expected to be a structDef.");
        return false;
    }
    return CheckInheritDeclMembers(decl, chirNode, globalCache);
}

bool CheckFunc(const AST::FuncDecl& decl, const Value& chirNode)
{
    if (!Is<Function>(chirNode)) {
        Errorln(chirNode.GetIdentifier() + " is expected to be a func.");
        return false;
    }
    // not check member method, it will check in customDef
    if (decl.outerDecl != nullptr) {
        return true;
    }
    auto astTy = decl.GetTy();
    auto chirTy = chirNode.GetType();
    if (!CheckType(astTy, *chirTy)) {
        bool report = true;
        if (decl.TestAttr(AST::Attribute::SPECIFIC) && chirNode.TestAttr(Attribute::DESERIALIZED)) {
            // `specific` function type can be subtype of `common` function type.
            // We keep origin type in CHIR, however AST type is updated. Thus it's not an error.
            report = false;
        }

        if (report) {
            Errorln(chirNode.GetIdentifier() + " is expected to be " + AST::Ty::ToString(astTy.Ty()) + ".");
            return false;
        }
    }
    return true;
}

bool CheckVar(const AST::VarDecl& decl, const Value& chirNode)
{
    if (!Is<GlobalVar>(chirNode)) {
        Errorln(chirNode.GetIdentifier() + " is expected to be a globalVar.");
        return false;
    }
    auto astTy = decl.GetTy();
    auto chirTy = chirNode.GetType();
    CJC_NULLPTR_CHECK(chirTy);
    if (!CheckType(astTy, *chirTy)) {
        Errorln(chirNode.GetIdentifier() + " is expected to be " + astTy.String() + ".");
        return false;
    }
    return true;
}
} // namespace

namespace Cangjie::CHIR {
bool AST2CHIRCheckCustomTypeDef(
    const AST::Node& astNode, const CustomTypeDef& chirNode, const AST2CHIRNodeMap<Value>& globalCache)
{
    if (!astNode.IsNominalDecl()) {
        InternalError("unsupported decl");
        return false;
    }
    auto ret = true;
    auto& decl = static_cast<const AST::Decl&>(astNode);
    if (decl.identifier != chirNode.GetSrcCodeIdentifier()) {
        Errorln(chirNode.GetIdentifier() + "'srcIdentifier is expected to be " + decl.identifier + ".");
        ret = false;
    }
    if (decl.mangledName != chirNode.GetIdentifierWithoutPrefix()) {
        Errorln(chirNode.GetIdentifier() + "'identifier is expected to be " + decl.mangledName + ".");
        ret = false;
    }

    if (astNode.astKind == AST::ASTKind::CLASS_DECL || astNode.astKind == AST::ASTKind::INTERFACE_DECL) {
        return CheckClassLike(static_cast<const AST::ClassLikeDecl&>(decl), chirNode, globalCache) && ret;
    } else if (astNode.astKind == AST::ASTKind::ENUM_DECL) {
        return CheckEnum(static_cast<const AST::EnumDecl&>(decl), chirNode, globalCache) && ret;
    } else if (astNode.astKind == AST::ASTKind::STRUCT_DECL) {
        return CheckStruct(static_cast<const AST::StructDecl&>(decl), chirNode, globalCache) && ret;
    }
    return ret;
}

bool AST2CHIRCheckValue(const AST::Node& astNode, const Value& chirNode)
{
    if (!astNode.IsDecl()) {
        return true;
    }
    auto& decl = static_cast<const AST::Decl&>(astNode);
    if (astNode.astKind == AST::ASTKind::VAR_DECL) {
        return CheckVar(static_cast<const AST::VarDecl&>(decl), chirNode);
    } else if (astNode.astKind == AST::ASTKind::FUNC_DECL) {
        return CheckFunc(static_cast<const AST::FuncDecl&>(decl), chirNode);
    }
    return true;
}
} // namespace CHIR
