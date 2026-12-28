// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the Type class in CHIR.
 */

#include "cangjie/CHIR/IR/Type/Type.h"

#include <iostream>

#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/CHIR/IR/Type/ClassDef.h"
#include "cangjie/CHIR/IR/Type/EnumDef.h"
#include "cangjie/CHIR/IR/Type/ExtendDef.h"
#include "cangjie/CHIR/IR/Type/StructDef.h"
#include "cangjie/CHIR/Utils/Utils.h"
#include "cangjie/Utils/CheckUtils.h"

using namespace Cangjie::CHIR;

namespace {
// A null equality output requires an immediate match. Otherwise, keep conditions involving
// unknown argument types so the caller can decide applicability in its own generic context.
bool MatchTypePattern(const Type& pattern, const Type& actual,
    std::unordered_map<const GenericType*, Type*>& mapping,
    std::vector<std::pair<Type*, Type*>>* equalities = nullptr)
{
    if (auto generic = Cangjie::DynamicCast<const GenericType*>(&pattern)) {
        auto [it, inserted] = mapping.emplace(generic, const_cast<Type*>(&actual));
        if (inserted || it->second == &actual) {
            return true;
        }
        if (equalities == nullptr || (!it->second->IsGenericRelated() && !actual.IsGenericRelated())) {
            return false;
        }
        equalities->emplace_back(it->second, const_cast<Type*>(&actual));
        return true;
    }
    if (&pattern == &actual) {
        return true;
    }
    if (actual.IsGeneric()) {
        if (equalities == nullptr) {
            return false;
        }
        // Keep the source pattern: extracting its parameters is deferred until actual is known.
        equalities->emplace_back(const_cast<Type*>(&actual), const_cast<Type*>(&pattern));
        return true;
    }
    if (pattern.GetTypeKind() != actual.GetTypeKind() || !(pattern.GetModalInfo() == actual.GetModalInfo())) {
        return false;
    }
    if (auto custom = Cangjie::DynamicCast<const CustomType*>(&pattern)) {
        if (custom->GetCustomTypeDef() != Cangjie::StaticCast<const CustomType&>(actual).GetCustomTypeDef()) {
            return false;
        }
    }
    if (auto array = Cangjie::DynamicCast<const VArrayType*>(&pattern)) {
        if (array->GetSize() != Cangjie::StaticCast<const VArrayType&>(actual).GetSize()) {
            return false;
        }
    }
    if (auto array = Cangjie::DynamicCast<const RawArrayType*>(&pattern)) {
        if (array->GetDims() != Cangjie::StaticCast<const RawArrayType&>(actual).GetDims()) {
            return false;
        }
    }
    if (auto function = Cangjie::DynamicCast<const FuncType*>(&pattern)) {
        auto& actualFunction = Cangjie::StaticCast<const FuncType&>(actual);
        if (function->IsCFunc() != actualFunction.IsCFunc() ||
            function->HasVarArg() != actualFunction.HasVarArg()) {
            return false;
        }
    }
    auto patternArgs = pattern.GetTypeArgs();
    auto actualArgs = actual.GetTypeArgs();
    if (patternArgs.size() != actualArgs.size()) {
        return false;
    }
    for (size_t i = 0; i < patternArgs.size(); ++i) {
        if (!MatchTypePattern(*patternArgs[i], *actualArgs[i], mapping, equalities)) {
            return false;
        }
    }
    return true;
}

bool IsCopyableInterfaceDef(ClassDef& def)
{
    if (IsExpectedCustomType(*def.GetType(), Cangjie::CORE_PACKAGE_NAME, std::string(Cangjie::COPY_NAME))) {
        return true;
    }
    for (auto parent : def.GetImplementedInterfaceDefs()) {
        if (IsCopyableInterfaceDef(*parent)) {
            return true;
        }
    }
    return false;
}

bool ImplementsCopyable(const CustomTypeDef& def)
{
    auto interfaces = def.GetImplementedInterfaceDefs();
    return std::any_of(interfaces.begin(), interfaces.end(), [](auto interfaceDef) {
        return IsCopyableInterfaceDef(*interfaceDef);
    });
}

bool MatchesCopyableExtension(const ExtendDef& extend, Type& type, CHIRBuilder& builder)
{
    auto pattern = extend.GetExtendedType();
    auto [matches, typeArgs] = pattern->CalculateGenericTyMapping(type);
    if (!matches || ReplaceRawGenericArgType(*pattern, typeArgs, builder) != &type) {
        return false;
    }
    for (const auto& [param, arg] : typeArgs) {
        for (auto bound : param->GetUpperBounds()) {
            if (!arg->IsEqualOrSubTypeOf(*ReplaceRawGenericArgType(*bound, typeArgs, builder), builder)) {
                return false;
            }
        }
    }
    return true;
}
} // namespace

Type::Type(TypeKind kind, ModalInfo modal) : kind(kind), modal(modal)
{
    for (auto ty : argTys) {
        CJC_NULLPTR_CHECK(ty);
    }
}

std::string Type::FormatWithModal(const std::string& baseStr) const
{
    if (!IsModal()) {
        return baseStr;
    }
    return baseStr + " " + modal.ToString();
}

bool Type::IsNumericLike() const
{
    return IsNumeric() || IsRune() || IsBoolean();
}

static size_t HashArgTypes(const std::vector<Type*>& argTys)
{
    std::size_t hashVal = 0;
    for (auto argTy : argTys) {
        HashCombine(hashVal, argTy);
    }
    return hashVal;
}

static const std::string PrintArgTys(const std::string& prefix,
    const std::vector<Type*>& argTys, const std::string& suffix, bool isSrcCodeString = false)
{
    std::stringstream ss;
    if (argTys.size() == 0) {
        return "";
    }
    if (isSrcCodeString) {
        ss << prefix << argTys[0]->ToSrcCodeString();
    } else {
        ss << prefix << argTys[0]->ToString();
    }
    for (size_t loop = 1; loop < argTys.size(); loop++) {
        if (isSrcCodeString) {
            ss << "," << argTys[loop]->ToSrcCodeString();
        } else {
            ss << "," << argTys[loop]->ToString();
        }
    }
    ss << suffix;
    return ss.str();
}

bool Type::IsAutoEnv() const
{
    return kind == TYPE_CLASS && IsClosureConversionEnvClass(*StaticCast<const ClassType*>(this)->GetClassDef());
}

bool Type::IsAutoEnvBase() const
{
    if (kind != TYPE_CLASS) {
        return false;
    }
    auto classDef = StaticCast<const ClassType*>(this)->GetClassDef();
    return IsClosureConversionEnvClass(*classDef) && classDef->TestAttr(Attribute::ABSTRACT);
}

bool Type::IsAutoEnvInstBase() const
{
    return IsAutoEnvBase() && argTys.empty();
}

bool Type::IsAutoEnvGenericBase() const
{
    return IsAutoEnvBase() && !argTys.empty();
}

bool Type::IsString() const
{
    return IsExpectedCustomType(*this, CORE_PACKAGE_NAME, STD_LIB_STRING);
}

bool Type::IsClassRef([[maybe_unused]] bool nullable) const
{
    if (!IsRef()) {
        return false;
    }
    auto& rt = StaticCast<const CHIR::RefType&>(*this);
    const auto tmpTy = rt.GetBaseType();
    return tmpTy->IsClass();
}

bool Type::IsConstant() const
{
    if (!IsTuple()) {
        return IsInteger() || IsFloat() || IsRune() || IsBoolean() || IsUnit() || IsString();
    }
    auto tupleType = static_cast<const TupleType*>(this);
    return std::all_of(tupleType->argTys.begin(), tupleType->argTys.end(),
        [](const Type* type) { return type->IsConstant(); });
}

bool Type::IsStructArray() const
{
    return IsExpectedCustomType(*this, CORE_PACKAGE_NAME, STD_LIB_ARRAY);
}

bool Type::IsBuiltinType() const
{
    return (kind >= CHIR::Type::TypeKind::TYPE_INT8 && kind <= CHIR::Type::TypeKind::TYPE_VOID) ||
        (kind >= CHIR::Type::TypeKind::TYPE_RAWARRAY && kind <= CHIR::Type::TypeKind::TYPE_CSTRING);
}

std::string Type::ToString() const
{
    auto ite = TYPEKIND_TO_STRING.find(kind);
    auto base = ite == TYPEKIND_TO_STRING.end() ? "UnknownType" : ite->second;
    return FormatWithModal(base);
}

std::string Type::ToSrcCodeString() const
{
    return ToString();
}

Type* Type::StripAllRefs() const
{
    Type* baseTy = const_cast<Type*>(this);
    while (baseTy->IsRef()) {
        baseTy = StaticCast<RefType*>(baseTy)->GetBaseType();
    }
    return baseTy;
}

bool Type::IsCopyable(CHIRBuilder& builder) const
{
    if (IsPrimitive() || IsCPointer() || IsCString() || IsVoid()) {
        return true;
    }
    if (IsTuple() || IsVArray()) {
        const auto& elements = GetTypeArgs();
        return std::all_of(elements.begin(), elements.end(), [&builder](auto element) {
            return element->IsCopyable(builder);
        });
    }
    if (auto generic = DynamicCast<GenericType>(this)) {
        const auto& bounds = generic->GetUpperBounds();
        return std::any_of(bounds.begin(), bounds.end(), [](auto bound) {
            auto classType = DynamicCast<ClassType>(bound->StripAllRefs());
            return classType && classType->GetClassDef() && IsCopyableInterfaceDef(*classType->GetClassDef());
        });
    }
    auto structure = DynamicCast<StructType>(this);
    if (!structure) {
        return false;
    }
    auto def = structure->GetStructDef();
    if (def->IsCopyable()) {
        return true;
    }
    for (auto extend : def->GetDeclaredExtends()) {
        if (!ImplementsCopyable(*extend)) {
            continue;
        }
        // Match the actual type arguments and constraints before using the extension.
        if (MatchesCopyableExtension(*extend, *GetDataType(builder), builder)) {
            return true;
        }
    }
    return false;
}

bool Type::IsLocalRegion(CHIRBuilder& builder) const
{
    // A box lives in the region of the value it holds: the modal sits on the box's base type,
    // not on the wrapper itself (same as RefType).
    if (IsBox()) {
        return StaticCast<const CHIR::BoxType*>(this)->GetBaseType()->IsLocalRegion(builder);
    } else {
        return IsModal() && !IsCopyable(builder);
    }
}

bool Type::IsMustLocalRegion(CHIRBuilder& builder) const
{
    if (IsBox()) {
        return StaticCast<const CHIR::BoxType*>(this)->GetBaseType()->IsMustLocalRegion(builder);
    } else {
        return modal.Local() == Mode::MUST && !IsCopyable(builder);
    }
}

bool Type::IsMaybeLocalRegion(CHIRBuilder& builder) const
{
    if (IsBox()) {
        return StaticCast<const CHIR::BoxType*>(this)->GetBaseType()->IsMaybeLocalRegion(builder);
    } else {
        return modal.Local() == Mode::MAYBE && !IsCopyable(builder);
    }
}

bool Type::IsReferenceTypeWithRefDims(size_t dims) const
{
    if (GetRefDims(*this) != dims) {
        return false;
    }
    return StripAllRefs()->IsReferenceType();
}

bool Type::IsValueOrGenericTypeWithRefDims(size_t dims) const
{
    if (GetRefDims(*this) != dims) {
        return false;
    }
    auto strippedTy = StripAllRefs();
    return strippedTy->IsValueType() || strippedTy->IsGeneric();
}

bool Type::IsAny() const
{
    if (kind != TYPE_CLASS) {
        return false;
    }
    return IsCoreAny(*static_cast<const ClassType*>(this)->GetClassDef());
}

bool Type::IsCJFunc() const
{
    if (kind != TYPE_FUNC) {
        return false;
    }
    // is func, but not CFunc
    return !static_cast<const FuncType*>(this)->isCFunc;
}

bool Type::IsCFunc() const
{
    if (kind != TYPE_FUNC) {
        return false;
    }
    return static_cast<const FuncType*>(this)->isCFunc;
}

bool Type::IsCType() const
{
    return IsExpectedCustomType(*this, CORE_PACKAGE_NAME, CTYPE_NAME);
}

std::vector<Function*> Type::GetDeclareAndExtendMethods([[maybe_unused]] CHIRBuilder& builder) const
{
#ifdef NDEBUG
    return {};
#else
    CJC_ABORT();
#endif
}

Function* Type::GetExpectedFunc([[maybe_unused]] const std::string& funcName, [[maybe_unused]] FuncType& funcType,
    [[maybe_unused]] bool isStatic, [[maybe_unused]] std::vector<Type*>& funcInstTypeArgs,
    [[maybe_unused]] CHIRBuilder& builder, [[maybe_unused]] bool checkAbstractMethod)
{
    return nullptr;
}

void Type::Dump() const
{
    std::cout << ToString() << std::endl;
}

size_t Type::Hash() const
{
    std::size_t hashVal = HashArgTypes(argTys);
    HashValue(hashVal, kind);
    HashValue(hashVal, modal.Local());
    return hashVal;
}

bool Type::operator==(const Type& other) const
{
    return kind == other.kind && argTys == other.argTys && modal == other.modal;
}

bool ExtendInfo::IsApplicable(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    // GetCandidateExtends retains only equalities unresolved after generic substitution.
    // All equalities and generic bounds must be proved to be applicable.
    // False means "not proved applicable"; unresolved candidates may still match after instantiation.
    if (!typeEqualities.empty()) {
        return false;
    }
    for (const auto& [subject, bounds] : genericConstraints) {
        for (auto bound : bounds) {
            std::set<std::pair<const Type*, const Type*>> path = visited ? *visited :
                std::set<std::pair<const Type*, const Type*>>{};
            if (!subject->IsEqualOrSubTypeOf(*bound, builder, &path)) {
                return false;
            }
        }
    }
    return true;
}

std::vector<ExtendInfo> Type::GetCandidateExtends(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    std::vector<ExtendInfo> result;
    auto actual = GetDataType(builder);
    for (auto extend : GetDeclaredExtends(&builder)) {
        ExtendInfo info;
        info.extendDef = extend;
        std::vector<std::pair<Type*, Type*>> pendingEqualities;
        if (!MatchTypePattern(*extend->GetExtendedType(), *actual, info.genericTypeMap, &pendingEqualities)) {
            continue;
        }
        bool impossible = false;
        // Finish matching before substitution, since later arguments can complete the mapping.
        for (const auto& [left, right] : pendingEqualities) {
            auto actualLeft = ReplaceRawGenericArgType(*left, info.genericTypeMap, builder);
            auto actualRight = ReplaceRawGenericArgType(*right, info.genericTypeMap, builder);
            if (actualLeft == actualRight) {
                continue;
            }
            if (!actualLeft->IsGenericRelated() && !actualRight->IsGenericRelated()) {
                impossible = true;
                break;
            }
            info.typeEqualities.emplace_back(actualLeft, actualRight);
        }
        for (auto parameter : extend->GetGenericTypeParams()) {
            auto subject = ReplaceRawGenericArgType(*parameter, info.genericTypeMap, builder);
            for (auto upper : parameter->GetUpperBounds()) {
                auto bound = ReplaceRawGenericArgType(*upper, info.genericTypeMap, builder);
                if (!subject->IsGenericRelated() && !bound->IsGenericRelated()) {
                    std::set<std::pair<const Type*, const Type*>> path = visited ? *visited :
                        std::set<std::pair<const Type*, const Type*>>{};
                    if (!subject->IsEqualOrSubTypeOf(*bound, builder, &path)) {
                        impossible = true;
                        break;
                    }
                }
                auto& bounds = info.genericConstraints[subject];
                if (std::find(bounds.begin(), bounds.end(), bound) == bounds.end()) {
                    bounds.emplace_back(bound);
                }
            }
            if (impossible) {
                break;
            }
        }
        if (!impossible) {
            result.emplace_back(std::move(info));
        }
    }
    return result;
}

std::vector<ApplicableExtendInfo> Type::GetApplicableExtends(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    std::vector<ApplicableExtendInfo> result;
    for (auto& info : GetCandidateExtends(builder, visited)) {
        if (info.IsApplicable(builder, visited)) {
            result.push_back({info.extendDef, std::move(info.genericTypeMap)});
        }
    }
    return result;
}

const std::vector<ExtendDef*>& Type::GetDeclaredExtends([[maybe_unused]] CHIRBuilder* builder) const
{
    // Types with registered extensions override this accessor.
    static const std::vector<ExtendDef*> noExtends;
    return noExtends;
}

std::vector<ClassType*> Type::GetSuperTypesRecusively([[maybe_unused]] CHIRBuilder& builder,
    [[maybe_unused]] std::set<std::pair<const Type*, const Type*>>* visited)
{
    CJC_ABORT();
    return std::vector<ClassType*>{};
}

bool Type::IsBoxRefTypeOf(const Type& baseType) const
{
    if (!this->IsRef()) {
        return false;
    }
    auto boxType = StaticCast<const RefType*>(this)->GetBaseType();
    if (!boxType->IsBox()) {
        return false;
    }
    return StaticCast<BoxType*>(boxType)->GetBaseType() == &baseType;
}

IntType::IntType(TypeKind kind, ModalInfo modal) : NumericType(kind, modal)
{
    CJC_ASSERT(kind >= TYPE_INT8 && kind <= TYPE_UINT_NATIVE);
}

FloatType::FloatType(TypeKind kind, ModalInfo modal) : NumericType(kind, modal)
{
    CJC_ASSERT(kind >= TYPE_FLOAT16 && kind <= TYPE_FLOAT64);
}

std::string FuncType::ToString() const
{
    std::stringstream ss;
    ss << "(";
    auto paramTys = GetParamTypes();
    for (unsigned i = 0; i < paramTys.size(); i++) {
        if (i > 0) {
            ss << ", ";
        }
        ss << paramTys[i]->ToString();
    }
    if (IsCFunc() && HasVarArg()) {
        ss << "...";
    }
    ss << ")";
    ss << " -> " << GetReturnType()->ToString();
    auto str = isCFunc ? "CFunc<" + ss.str() + ">" : ss.str();
    if (!isCFunc && IsModal()) {
        str = "(" + str + ")";
    }
    return FormatWithModal(str);
}

std::string FuncType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << "(";
    auto paramTys = GetParamTypes();
    for (unsigned i = 0; i < paramTys.size(); i++) {
        if (i > 0) {
            ss << ", ";
        }
        ss << paramTys[i]->ToSrcCodeString();
    }
    if (IsCFunc() && HasVarArg()) {
        ss << "...";
    }
    ss << ")";
    ss << " -> " << GetReturnType()->ToSrcCodeString();
    auto str = isCFunc ? "CFunc<" + ss.str() + ">" : ss.str();
    if (!isCFunc && IsModal()) {
        str = "(" + str + ")";
    }
    return FormatWithModal(str);
}

size_t FuncType::Hash() const
{
    std::size_t hashVal = HashArgTypes(argTys);
    HashValue(hashVal, isCFunc);
    HashValue(hashVal, hasVarArg);
    HashValue(hashVal, kind);
    HashValue(hashVal, modal.Local());
    return hashVal;
}

bool FuncType::operator==(const Type& other) const
{
    auto it = DynamicCast<const FuncType*>(&other);
    return it && modal == it->modal && argTys == it->argTys && (isCFunc == it->isCFunc) && (hasVarArg == it->hasVarArg);
}

CustomType::CustomType(TypeKind kind, CustomTypeDef* def, const std::vector<Type*>& typeArgs, ModalInfo modal)
    : Type(kind, modal), def(def)
{
    CJC_NULLPTR_CHECK(def);
    CJC_ASSERT((kind == TYPE_CLASS && def->GetCustomKind() == CustomDefKind::TYPE_CLASS) ||
        (kind == TYPE_STRUCT && def->GetCustomKind() == CustomDefKind::TYPE_STRUCT) ||
        (kind == TYPE_ENUM && def->GetCustomKind() == CustomDefKind::TYPE_ENUM));
    this->argTys = typeArgs;
}

CustomTypeDef* CustomType::GetCustomTypeDef() const
{
    CJC_ASSERT(def != nullptr);
    return def;
}

std::vector<ClassType*> CustomType::GetSuperTypesRecusively(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited)
{
    std::vector<ClassType*> inheritanceList;
    for (auto interface : GetImplementedInterfaceTys(&builder, visited)) {
        GetAllInstantiatedParentType(*interface, builder, inheritanceList, visited);
    }
    if (auto classTy = DynamicCast<ClassType*>(this)) {
        auto superClass = classTy->GetSuperClassTy(&builder);
        if (superClass != nullptr) {
            GetAllInstantiatedParentType(*superClass, builder, inheritanceList, visited);
        }
    }
    return inheritanceList;
}

void CustomType::GetInstMap(std::unordered_map<const GenericType*, Type*>& instMap, CHIRBuilder& builder) const
{
    // how to cache the result
    auto customTypeDef = GetCustomTypeDef();
    auto customTypeDefGenericParams = customTypeDef->GetGenericTypeParams();
    auto customTypeGenericArgs = GetGenericArgs();
    if (!customTypeDefGenericParams.empty()) {
        CJC_ASSERT(customTypeDefGenericParams.size() == customTypeGenericArgs.size());
    }
    for (size_t i = 0; i < customTypeDefGenericParams.size(); ++i) {
        instMap.emplace(customTypeDefGenericParams[i], customTypeGenericArgs[i]);
    }

    for (auto parentInterfaceTy : customTypeDef->GetImplementedInterfaceTys()) {
        auto parentInterfaceDef = parentInterfaceTy->GetCustomTypeDef();
        auto parentInterfaceDefGenericParams = parentInterfaceDef->GetGenericTypeParams();
        auto instParentInterfaceTy =
            StaticCast<ClassType*>(ReplaceRawGenericArgType(*parentInterfaceTy, instMap, builder));
        auto parentInterfaceTypeGenericArgs = instParentInterfaceTy->GetGenericArgs();
        if (!customTypeDefGenericParams.empty()) {
            CJC_ASSERT(parentInterfaceDefGenericParams.size() == parentInterfaceTypeGenericArgs.size());
        }
        for (size_t i = 0; i < parentInterfaceDefGenericParams.size(); ++i) {
            instMap.emplace(parentInterfaceDefGenericParams[i], parentInterfaceTypeGenericArgs[i]);
        }
        parentInterfaceTy->GetInstMap(instMap, builder);
    }

    if (DynamicCast<ClassType*>(this)) {
        auto classTypeDef = StaticCast<ClassDef*>(customTypeDef);
        auto parentClassTy = classTypeDef->GetSuperClassTy();
        if (parentClassTy) {
            auto parentClassDef = parentClassTy->GetCustomTypeDef();
            auto parentClassDefGenericParams = parentClassDef->GetGenericTypeParams();
            auto instparentClassTy = StaticCast<ClassType*>(ReplaceRawGenericArgType(*parentClassTy, instMap, builder));
            auto parentClassTypeGenericArgs = instparentClassTy->GetGenericArgs();
            if (!parentClassDefGenericParams.empty()) {
                CJC_ASSERT(parentClassDefGenericParams.size() == parentClassTypeGenericArgs.size());
            }
            for (size_t i = 0; i < parentClassDefGenericParams.size(); ++i) {
                instMap.emplace(parentClassDefGenericParams[i], parentClassTypeGenericArgs[i]);
            }
            parentClassTy->GetInstMap(instMap, builder);
        }
    }
}

std::vector<Type*> CustomType::GetGenericArgs() const
{
    return argTys;
}

const std::vector<ExtendDef*>& CustomType::GetDeclaredExtends([[maybe_unused]]CHIRBuilder* builder) const
{
    return GetCustomTypeDef()->GetDeclaredExtends();
}

std::pair<Type*, bool> CustomType::GetInstMemberTypeByPathCheckingReadOnly(
    const std::vector<uint64_t>& path, CHIRBuilder& builder) const
{
    if (path.empty()) {
#ifdef NDEBUG
        return {const_cast<CustomType*>(this), false};
#else
        CJC_ABORT();
#endif
    }
    auto customTypeDef = GetCustomTypeDef();
    auto currentIdx = path.front();
    auto member = customTypeDef->GetAllInstanceVars()[currentIdx];
    // if one member is readonly in path, the result is readonly
    bool isReadOnly = member.TestAttr(Attribute::READONLY);
    auto memberTys = const_cast<CustomType*>(this)->GetInstantiatedMemberTys(builder);
    CJC_ASSERT(currentIdx < memberTys.size());
    auto memberTy = memberTys[currentIdx];
    if (path.size() > 1) {
        auto pureMemberTy = memberTy;
        while (pureMemberTy->IsRef()) {
            pureMemberTy = StaticCast<RefType*>(pureMemberTy)->GetBaseType();
        }
        if (pureMemberTy->IsNominal()) {
            auto subPath = path;
            subPath.erase(subPath.begin());
            auto [memberType, isMemberReadOnly] =
                StaticCast<CustomType*>(pureMemberTy)->GetInstMemberTypeByPathCheckingReadOnly(subPath, builder);
            return {memberType, isReadOnly || isMemberReadOnly};
        } else if (pureMemberTy->IsGeneric()) {
            auto subPath = path;
            subPath.erase(subPath.begin());
            auto [memberType, isMemberReadOnly] =
                StaticCast<GenericType*>(pureMemberTy)->GetInstMemberTypeByPathCheckingReadOnly(subPath, builder);
            return {memberType, isReadOnly || isMemberReadOnly};
        } else {
            CJC_ABORT();
        }
    }
    return {memberTy, isReadOnly};
}

std::vector<Type*> CustomType::CalculateCurDefInstantiatedMemberTys(CHIRBuilder& builder)
{
    auto genericTypes = def->GetGenericTypeParams();
    if (!genericTypes.empty()) {
        CJC_ASSERT(argTys.size() == genericTypes.size());
    }
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (size_t i = 0; i < genericTypes.size(); ++i) {
        replaceTable.emplace(genericTypes[i], argTys[i]);
    }

    std::vector<Type*> ret;
    for (auto& var : def->GetDirectInstanceVars()) {
        auto memberTy = ReplaceRawGenericArgType(*var.type, replaceTable, builder);
        if (auto accessModal = var.TestAttr(Attribute::DEMODE) ? ModalInfo{} : GetModalInfo();
            accessModal.Local() != Mode::NONE) {
            memberTy = builder.WithModal(memberTy, accessModal);
        }
        ret.emplace_back(memberTy);
    }
    return ret;
}

std::vector<Type*> CustomType::GetInstantiatedMemberTys(CHIRBuilder& builder)
{
    std::vector<Type*> ret;
    if (auto classTy = DynamicCast<ClassType*>(this); classTy && classTy->GetSuperClassTy(&builder) != nullptr) {
        auto superTy = classTy->GetSuperClassTy(&builder);
        if (IsModal()) {
            superTy = StaticCast<ClassType*>(builder.WithModal(superTy, GetModalInfo()));
        }
        ret = superTy->GetInstantiatedMemberTys(builder);
    }

    std::unique_lock<std::mutex> lock(setInstMemberTyMtx);
    if (hasSetInstMemberTy) {
        ret.insert(ret.end(), instantiatedMemberTys.begin(), instantiatedMemberTys.end());
        return ret;
    } else {
        instantiatedMemberTys = CalculateCurDefInstantiatedMemberTys(builder);
        ret.insert(ret.end(), instantiatedMemberTys.begin(), instantiatedMemberTys.end());
        hasSetInstMemberTy = true;
        return ret;
    }
}

std::vector<Function*> CustomType::GetDeclareAndExtendMethods(CHIRBuilder& builder) const
{
    auto allMethods = def->GetMethods();
    for (const auto& extend : GetApplicableExtends(builder)) {
        auto m = extend.extendDef->GetMethods();
        allMethods.insert(allMethods.end(), m.begin(), m.end());
    }
    return allMethods;
}

std::string CustomType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << def->GetSrcCodeIdentifier();
    ss << PrintArgTys("<", argTys, ">", true);
    return FormatWithModal(ss.str());
}

size_t CustomType::Hash() const
{
    std::size_t hashVal = HashArgTypes(argTys);
    HashValue(hashVal, def);
    HashValue(hashVal, modal.Local());
    return hashVal;
}

bool CustomType::operator==(const Type& other) const
{
    auto it = DynamicCast<const CustomType*>(&other);
    return it && modal == it->modal && argTys == it->argTys && (def == it->def);
}

ClassType::ClassType(ClassDef* classDef, const std::vector<Type*>& genericArgs, ModalInfo modal)
    : CustomType(TypeKind::TYPE_CLASS, classDef, genericArgs, modal)
{
}

std::string ClassType::ToString() const
{
    std::stringstream ss;
    ss << "Class";
    if (def != nullptr) {
        ss << "-" << def->GetIdentifierWithoutPrefix();
    }
    ss << PrintArgTys("<", argTys, ">");
    return FormatWithModal(ss.str());
}

ClassDef* ClassType::GetClassDef() const
{
    CJC_ASSERT(def != nullptr);
    return StaticCast<ClassDef*>(def);
}

ClassType* ClassType::CalculateSuperClassTy(CHIRBuilder& builder)
{
    auto genericTypes = def->GetGenericTypeParams();
    if (!genericTypes.empty()) {
        CJC_ASSERT(argTys.size() == genericTypes.size());
    }
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (size_t i = 0; i < genericTypes.size(); ++i) {
        replaceTable.emplace(genericTypes[i], argTys[i]);
    }
    ClassType* result{nullptr};
    if (auto sup = StaticCast<ClassDef*>(def)->GetSuperClassTy()) {
        result = StaticCast<ClassType*>(ReplaceRawGenericArgType(*sup, replaceTable, builder));
    }
    return result;
}

ClassType* ClassType::GetSuperClassTy(CHIRBuilder* builder)
{
    std::unique_lock<std::mutex> lock(setSuperClassMtx);
    if (hasSetSuperClass) {
        return superClassTy;
    } else {
        CJC_NULLPTR_CHECK(builder);
        superClassTy = CalculateSuperClassTy(*builder);
        hasSetSuperClass = true;
        return superClassTy;
    }
}

bool ClassType::IsDirectSuperTypeOf(Type& subType, CHIRBuilder& builder) const
{
    if (auto builtinTy = DynamicCast<BuiltinType*>(&subType)) {
        for (auto super : builtinTy->GetSuperTypes(builder)) {
            if (super == this) {
                return true;
            }
        }
    } else if (auto customTy = DynamicCast<CustomType*>(&subType)) {
        for (auto super : customTy->GetImplementedInterfaceTys(&builder)) {
            if (super == this) {
                return true;
            }
        }
        if (auto classTy = DynamicCast<ClassType*>(customTy)) {
            if (classTy->GetSuperClassTy(&builder) == this) {
                return true;
            }
        }
    }
    return false;
}

Function* CustomType::GetExpectedFunc(const std::string& funcName, FuncType& funcType, bool isStatic,
    std::vector<Type*>& funcInstTypeArgs, CHIR::CHIRBuilder& builder, bool checkAbstractMethod)
{
    std::unordered_map<const GenericType*, Type*> replaceTable;
    auto classInstArgs = this->GetTypeArgs();
    auto classGenericArgs = this->GetCustomTypeDef()->GetGenericTypeParams();
    if (!classGenericArgs.empty()) {
        CJC_ASSERT(classInstArgs.size() == classGenericArgs.size());
    }
    for (size_t i = 0; i < classGenericArgs.size(); ++i) {
        replaceTable.emplace(classGenericArgs[i], classInstArgs[i]);
    }

    // visiting func must in order:
    // 1. func declared in current def and extend def
    // 2. func declared in super class def
    // 3. func declared in super interface, including extend def's super interface

    // current def
    
    if (auto func = GetCustomTypeDef()->GetExpectedFunc(
        funcName, funcType, isStatic, replaceTable, funcInstTypeArgs, builder, checkAbstractMethod)) {
        return func;
    }

    // extend def
    auto extends = GetApplicableExtends(builder);
    for (const auto& extend : extends) {
        auto extendMap = replaceTable;
        extendMap.insert(extend.genericTypeMap.begin(), extend.genericTypeMap.end());
        auto func = extend.extendDef->GetExpectedFunc(
            funcName, funcType, isStatic, extendMap, funcInstTypeArgs, builder, checkAbstractMethod);
        if (func != nullptr) {
            return func;
        }
    }

    // super class
    if (auto classTy = DynamicCast<ClassType*>(this); classTy &&
        classTy->GetClassDef()->GetSuperClassDef() != nullptr) {
        auto superClassTy = classTy->GetSuperClassTy(&builder);
        auto func = superClassTy->GetExpectedFunc(
            funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
        if (func != nullptr) {
            return func;
        }
    }

    // super interface
    for (auto superInterfaceTy : this->GetImplementedInterfaceTys(&builder)) {
        auto func = superInterfaceTy->GetExpectedFunc(
            funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
        if (func != nullptr) {
            return func;
        }
    }

    // extend def's super interface
    for (const auto& extend : extends) {
        for (auto ty : extend.extendDef->GetImplementedInterfaceTys()) {
            auto superInterfaceTy = ReplaceRawGenericArgType(*ty, extend.genericTypeMap, builder);
            auto func = StaticCast<ClassType*>(superInterfaceTy)->GetExpectedFunc(
                funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
            if (func != nullptr) {
                return func;
            }
        }
    }
    return nullptr;
}

Type* CustomType::GetExactParentType(
    const std::string& funcName, FuncType& funcType, bool isStatic,
    std::vector<Type*>& funcInstTypeArgs, CHIRBuilder& builder, bool checkAbstractMethod)
{
    std::unordered_map<const GenericType*, Type*> replaceTable;
    auto classInstArgs = this->GetTypeArgs();
    auto classGenericArgs = this->GetCustomTypeDef()->GetGenericTypeParams();
    if (!classGenericArgs.empty()) {
        CJC_ASSERT(classInstArgs.size() == classGenericArgs.size());
    }
    for (size_t i = 0; i < classGenericArgs.size(); ++i) {
        replaceTable.emplace(classGenericArgs[i], classInstArgs[i]);
    }

    // visiting func must in order:
    // 1. func declared in current def and extend def
    // 2. func declared in super class def
    // 3. func declared in super interface, including extend def's super interface
    
    // current def
    if (GetCustomTypeDef()->GetExpectedFunc(
        funcName, funcType, isStatic, replaceTable, funcInstTypeArgs, builder, checkAbstractMethod)) {
        return this;
    }

    // extend def
    auto extends = GetApplicableExtends(builder);
    for (const auto& extend : extends) {
        auto extendMap = replaceTable;
        extendMap.insert(extend.genericTypeMap.begin(), extend.genericTypeMap.end());
        if (extend.extendDef->GetExpectedFunc(
            funcName, funcType, isStatic, extendMap, funcInstTypeArgs, builder, checkAbstractMethod)) {
            return ReplaceRawGenericArgType(*extend.extendDef->GetExtendedType(), extendMap, builder);
        }
    }

    // super class
    if (auto classTy = DynamicCast<ClassType*>(this); classTy &&
        classTy->GetClassDef()->GetSuperClassDef() != nullptr) {
        Type* superClassTy = classTy->GetClassDef()->GetSuperClassTy();
        superClassTy = ReplaceRawGenericArgType(*superClassTy, replaceTable, builder);
        auto exactParentType = StaticCast<ClassType*>(superClassTy)->GetExactParentType(
            funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
        if (exactParentType != nullptr) {
            return exactParentType;
        }
    }

    // super interface
    for (auto ty : GetCustomTypeDef()->GetImplementedInterfaceTys()) {
        auto superInterfaceTy = ReplaceRawGenericArgType(*ty, replaceTable, builder);
        auto exactParentType = StaticCast<ClassType*>(superInterfaceTy)->GetExactParentType(
            funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
        if (exactParentType != nullptr) {
            return exactParentType;
        }
    }

    // extend def's super interface
    for (const auto& extend : extends) {
        for (auto ty : extend.extendDef->GetImplementedInterfaceTys()) {
            auto superInterfaceTy = ReplaceRawGenericArgType(*ty, extend.genericTypeMap, builder);
            auto result = StaticCast<ClassType*>(superInterfaceTy)->GetExactParentType(
                funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
            if (result != nullptr) {
                return result;
            }
        }
    }

    return nullptr;
}

std::vector<VTableSearchRes> CustomType::GetFuncIndexInVTable(
    const FuncCallType& funcCallType, CHIRBuilder& builder) const
{
    std::unordered_map<const GenericType*, Type*> replaceTable;
    auto classInstArgs = this->GetTypeArgs();
    auto classGenericArgs = this->GetCustomTypeDef()->GetGenericTypeParams();
    if (!classGenericArgs.empty()) {
        CJC_ASSERT(classInstArgs.size() == classGenericArgs.size());
    }
    for (size_t i = 0; i < classGenericArgs.size(); ++i) {
        replaceTable.emplace(classGenericArgs[i], classInstArgs[i]);
    }

    auto result = GetCustomTypeDef()->GetFuncIndexInVTable(funcCallType, replaceTable, builder);
    if (!result.empty()) {
        return result;
    }

    for (const auto& extend : GetApplicableExtends(builder)) {
        auto extendMap = extend.genericTypeMap;
        result = extend.extendDef->GetFuncIndexInVTable(funcCallType, extendMap, builder);
        if (!result.empty()) {
            return result;
        }
    }
    return result;
}

std::vector<ClassType*> CustomType::CalculateExtendImplementedInterfaceTys(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    std::vector<ClassType*> allParents;
    for (const auto& extend : GetApplicableExtends(builder, visited)) {
        for (auto p : extend.extendDef->GetImplementedInterfaceTys()) {
            auto instParent = StaticCast<ClassType*>(ReplaceRawGenericArgType(*p, extend.genericTypeMap, builder));
            allParents.emplace_back(instParent);
        }
    }
    return allParents;
}

std::vector<ClassType*> CustomType::CalculateImplementedInterfaceTys(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited)
{
    auto genericTypes = def->GetGenericTypeParams();
    if (!genericTypes.empty()) {
        CJC_ASSERT(argTys.size() == genericTypes.size());
    }
    auto instSuperInterfaceTys = CalculateExtendImplementedInterfaceTys(builder, visited);
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (size_t i = 0; i < genericTypes.size(); ++i) {
        replaceTable.emplace(genericTypes[i], argTys[i]);
    }
    for (auto ty : def->GetImplementedInterfaceTys()) {
        instSuperInterfaceTys.emplace_back(
            StaticCast<ClassType*>(ReplaceRawGenericArgType(*ty, replaceTable, builder)));
    }
    return instSuperInterfaceTys;
}

std::vector<ClassType*> CustomType::GetImplementedInterfaceTys(CHIRBuilder* builder,
    std::set<std::pair<const Type*, const Type*>>* visited)
{
    std::unique_lock<std::recursive_mutex> lock(setSuperInterfaceMtx);
    if (hasSetSuperInterface) {
        return implementedInterfaceTys;
    } else {
        CJC_NULLPTR_CHECK(builder);
        implementedInterfaceTys = CalculateImplementedInterfaceTys(*builder, visited);
        hasSetSuperInterface = true;
        return implementedInterfaceTys;
    }
}

std::vector<ClassType*> CustomType::GetImplementedInterfaceTysWithoutExtend(CHIRBuilder& builder)
{
    auto genericTypes = def->GetGenericTypeParams();
    if (!genericTypes.empty()) {
        CJC_ASSERT(argTys.size() == genericTypes.size());
    }
    std::vector<ClassType*> instSuperInterfaceTys;
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (size_t i = 0; i < genericTypes.size(); ++i) {
        replaceTable.emplace(genericTypes[i], argTys[i]);
    }
    for (auto ty : def->GetImplementedInterfaceTys()) {
        instSuperInterfaceTys.emplace_back(
            StaticCast<ClassType*>(ReplaceRawGenericArgType(*ty, replaceTable, builder)));
    }
    return instSuperInterfaceTys;
}

StructType::StructType(StructDef* structDef, const std::vector<Type*>& genericArgs, ModalInfo modal)
    : CustomType(TypeKind::TYPE_STRUCT, structDef, genericArgs, modal)
{
}

StructDef* StructType::GetStructDef() const
{
    CJC_ASSERT(def != nullptr);
    return StaticCast<StructDef*>(def);
}

std::string StructType::ToString() const
{
    std::stringstream ss;
    ss << "Struct";
    if (def != nullptr) {
        ss << "-" << def->GetIdentifierWithoutPrefix();
    }
    ss << PrintArgTys("<", argTys, ">");
    return FormatWithModal(ss.str());
}

EnumType::EnumType(EnumDef* enumDef, const std::vector<Type*>& genericArgs, ModalInfo modal)
    : CustomType(TypeKind::TYPE_ENUM, enumDef, genericArgs, modal)
{
}

bool EnumType::IsOption() const
{
    return IsCoreOption(*GetEnumDef());
}

EnumDef* EnumType::GetEnumDef() const
{
    CJC_ASSERT(def != nullptr);
    return StaticCast<EnumDef*>(def);
}

std::vector<EnumCtorInfo> EnumType::GetConstructorInfos(CHIRBuilder& builder) const
{
    auto ctors = GetEnumDef()->GetCtors();
    auto genericTypeParams = GetEnumDef()->GetGenericTypeParams();
    CJC_ASSERT(genericTypeParams.size() == argTys.size());
    std::unordered_map<const GenericType*, Type*> replaceTable;
    for (size_t i = 0; i < genericTypeParams.size(); ++i) {
        replaceTable.emplace(genericTypeParams[i], argTys[i]);
    }
    for (auto& ctor : ctors) {
        ctor.funcType = StaticCast<FuncType*>(ReplaceRawGenericArgType(*ctor.funcType, replaceTable, builder));
    }
    return ctors;
}

std::string EnumType::ToString() const
{
    std::stringstream ss;
    ss << "Enum";
    if (def != nullptr) {
        ss << "-" << def->GetIdentifierWithoutPrefix();
    }
    ss << PrintArgTys("<", argTys, ">");
    return FormatWithModal(ss.str());
}

bool EnumType::CheckIsBoxed(
    const EnumType& original, Type& curType, CHIRBuilder& builder, bool doCheck, std::unordered_set<Type*>& visited)
{
    if (doCheck && &curType == &original) {
        return true;
    }
    auto [_, res] = visited.emplace(&curType);
    if (!res) {
        return false;
    }
    if (curType.IsEnum()) {
        auto& enumType = StaticCast<EnumType&>(curType);
        for (auto& ctorInfo : enumType.GetConstructorInfos(builder)) {
            for (auto ty : ctorInfo.funcType->GetParamTypes()) {
                if (CheckIsBoxed(original, *ty, builder, true, visited)) {
                    return true;
                }
            }
        }
    } else if (curType.IsStruct()) {
        auto& structType = StaticCast<StructType&>(curType);
        for (auto ty : structType.GetInstantiatedMemberTys(builder)) {
            if (CheckIsBoxed(original, *ty, builder, true, visited)) {
                return true;
            }
        }
    } else if (curType.IsTuple()) {
        auto& tupleType = StaticCast<TupleType&>(curType);
        for (auto ty : tupleType.GetElementTypes()) {
            if (CheckIsBoxed(original, *ty, builder, true, visited)) {
                return true;
            }
        }
    }
    return false;
}

bool EnumType::IsBoxed(CHIRBuilder& builder)
{
    std::unordered_set<Type*> visited;
    return CheckIsBoxed(*this, *this, builder, false, visited);
}

std::string TupleType::ToString() const
{
    std::stringstream ss;
    ss << "Tuple";
    ss << PrintArgTys("(", argTys, ")");
    return FormatWithModal(ss.str());
}

std::string TupleType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << PrintArgTys("(", argTys, ")", true);
    return FormatWithModal(ss.str());
}

std::string RawArrayType::ToString() const
{
    CJC_ASSERT(!argTys.empty());
    auto elemTy = argTys[0];
    CJC_NULLPTR_CHECK(elemTy);
    std::stringstream ss;
    std::string prefix;
    std::string suffix;
    for (unsigned int i = 0; i < dims; i++) {
        prefix += "RawArray<";
        suffix += ">";
    }
    ss << prefix;
    ss << elemTy->ToString();
    ss << suffix;
    return FormatWithModal(ss.str());
}

std::string RawArrayType::ToSrcCodeString() const
{
    CJC_ASSERT(!argTys.empty());
    auto elemTy = argTys[0];
    CJC_NULLPTR_CHECK(elemTy);
    std::stringstream ss;
    std::string prefix;
    std::string suffix;
    for (unsigned int i = 0; i < dims; i++) {
        prefix += "RawArray<";
        suffix += ">";
    }
    ss << prefix;
    ss << elemTy->ToSrcCodeString();
    ss << suffix;
    return FormatWithModal(ss.str());
}

size_t RawArrayType::Hash() const
{
    std::size_t hashVal = HashArgTypes(argTys);
    HashValue(hashVal, dims);
    HashValue(hashVal, kind);
    HashValue(hashVal, modal.Local());
    return hashVal;
}

bool RawArrayType::operator==(const Type& other) const
{
    auto it = DynamicCast<const RawArrayType*>(&other);
    return it && modal == it->modal && argTys == it->argTys && (dims == it->dims);
}

std::string VArrayType::ToString() const
{
    std::stringstream ss;
    ss << "VArray<" << argTys[0]->ToString() << ", $" << std::to_string(size) << ">";
    return FormatWithModal(ss.str());
}

std::string VArrayType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << "VArray<" << argTys[0]->ToSrcCodeString() << ", $" << std::to_string(size) << ">";
    return FormatWithModal(ss.str());
}

size_t VArrayType::Hash() const
{
    std::size_t hashVal = HashArgTypes(argTys);
    HashValue(hashVal, size);
    HashValue(hashVal, kind);
    HashValue(hashVal, modal.Local());
    return hashVal;
}

bool VArrayType::operator==(const Type& other) const
{
    auto it = DynamicCast<const VArrayType*>(&other);
    return it && modal == it->modal && argTys == it->argTys && (size == it->size);
}

const std::vector<ExtendDef*>& CPointerType::GetDeclaredExtends(CHIRBuilder* builder) const
{
    if (!GetElementType()->IsUnit()) {
        CJC_NULLPTR_CHECK(builder);
        return builder->GetType<CPointerType>(builder->GetUnitTy())->GetDeclaredExtends(builder);
    } else {
        if (!IsModal()) {
            return extends;
        }
        return GetDataType(*builder)->GetDeclaredExtends(builder);
    }
}

std::string CPointerType::ToString() const
{
    std::stringstream ss;
    ss << "CPointer";
    ss << PrintArgTys("<", argTys, ">");
    return FormatWithModal(ss.str());
}

std::string CPointerType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << "CPointer";
    ss << PrintArgTys("<", argTys, ">", true);
    return FormatWithModal(ss.str());
}

std::string RefType::ToString() const
{
    std::stringstream ss;
    ss << argTys[0]->ToString() << "&";
    return FormatWithModal(ss.str());
}

std::string RefType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << argTys[0]->ToSrcCodeString();
    return FormatWithModal(ss.str());
}

std::string BoxType::ToString() const
{
    std::stringstream ss;
    ss << "Box<" << argTys[0]->ToString() << ">";
    return FormatWithModal(ss.str());
}

std::string BoxType::ToSrcCodeString() const
{
    std::stringstream ss;
    ss << argTys[0]->ToSrcCodeString();
    return FormatWithModal(ss.str());
}

std::string ThisType::ToString() const
{
    return FormatWithModal("This");
}

std::string ThisType::ToSrcCodeString() const
{
    return FormatWithModal("This");
}

Function* GenericType::GetExpectedFunc(const std::string& funcName, FuncType& funcType, bool isStatic,
    std::vector<Type*>& funcInstTypeArgs, CHIRBuilder& builder, bool checkAbstractMethod)
{
    for (auto upperBound : upperBounds) {
        auto func = upperBound->StripAllRefs()->GetExpectedFunc(
            funcName, funcType, isStatic, funcInstTypeArgs, builder, checkAbstractMethod);
        if (func != nullptr) {
            return func;
        }
    }
    return nullptr;
}

void GenericType::SetUpperBounds(const std::vector<Type*>& args)
{
    for (auto arg : args) {
        CJC_ASSERT(!arg->StripAllRefs()->IsValueType() && "Generic type upper bound should NOT be value type!");
    }
    upperBounds = args;
    std::sort(upperBounds.begin(), upperBounds.end(), [](auto l, auto r) {
        return l->ToString() < r->ToString();
    });
}

void GenericType::GetInstMap(std::unordered_map<const GenericType*, Type*>& instMap, CHIRBuilder& builder) const
{
    for (auto upperBound : upperBounds) {
        auto upperBoundCustomType = StaticCast<CustomType*>(upperBound->StripAllRefs());
        upperBoundCustomType->GetInstMap(instMap, builder);
    }
}

std::pair<Type*, bool> GenericType::GetInstMemberTypeByPathCheckingReadOnly(
    const std::vector<uint64_t>& path, CHIRBuilder& builder) const
{
    // Find the most child class type
    Type* concretType = nullptr;
    for (auto upperBound : upperBounds) {
        auto upperBoundCustomType = StaticCast<CustomType*>(upperBound->StripAllRefs());
        if (upperBoundCustomType->GetCustomTypeDef()->IsClassLike()) {
            if (concretType == nullptr) {
                concretType = upperBound;
            } else {
                if (upperBoundCustomType->IsEqualOrSubTypeOf(*concretType->StripAllRefs(), builder)) {
                    concretType = upperBound;
                }
            }
        }
    }
    CJC_NULLPTR_CHECK(concretType);
    return StaticCast<CustomType*>(
        concretType->StripAllRefs())->GetInstMemberTypeByPathCheckingReadOnly(path, builder);
}

size_t GenericType::Hash() const
{
    std::size_t hashVal{0};
    HashValue(hashVal, identifier);
    HashValue(hashVal, modal.Local());
    return hashVal;
}

bool GenericType::operator==(const Type& other) const
{
    auto it = DynamicCast<const GenericType*>(&other);
    return it && modal == it->modal && identifier == it->identifier;
}

std::string GenericType::ToString() const
{
    std::stringstream ss;
    ss << "Generic-" << identifier;
    return FormatWithModal(ss.str());
}

std::string GenericType::ToSrcCodeString() const
{
    return FormatWithModal(srcCodeIdentifier);
}

namespace Cangjie::CHIR {
Type* GetFieldOfType(Type& baseTy, uint64_t index, CHIRBuilder& builder)
{
    Type* type = nullptr;
    bool memberTyHasAccessModal = false;
    if (baseTy.IsRef()) {
        type = GetFieldOfType(*StaticCast<RefType&>(baseTy).GetBaseType(), index, builder);
    } else if (baseTy.IsTuple()) {
        auto& tupleTy = StaticCast<TupleType&>(baseTy);
        if (index < tupleTy.GetElementTypes().size()) {
            type = tupleTy.GetElementType(index);
        }
    } else if (baseTy.IsStruct()) {
        auto& structTy = StaticCast<StructType&>(baseTy);
        auto memberTys = structTy.GetInstantiatedMemberTys(builder);
        if (index < memberTys.size()) {
            type = memberTys[index];
            memberTyHasAccessModal = true;
        }
    } else if (baseTy.IsClass()) {
        auto& classTy = StaticCast<ClassType&>(baseTy);
        auto memberTys = classTy.GetInstantiatedMemberTys(builder);
        if (index < memberTys.size()) {
            type = memberTys[index];
            memberTyHasAccessModal = true;
        }
    } else if (baseTy.IsEnum()) {
        if (index == 0) {
            if (GetSelectorType(*StaticCast<EnumType&>(baseTy).GetEnumDef()) == Type::TypeKind::TYPE_BOOLEAN) {
                type = builder.GetBoolTy();
            } else {
                type = builder.GetUInt32Ty();
            }
        }
    } else if (baseTy.IsRawArray()) {
        type = StaticCast<RawArrayType&>(baseTy).GetElementType();
    }
    if (!memberTyHasAccessModal && baseTy.IsModal() && type != nullptr) {
        type = builder.WithModal(type, baseTy.GetModalInfo());
    }
    return type;
}

std::pair<bool, std::unordered_map<const GenericType*, Type*>> Type::CalculateGenericTyMapping(
    const Type& targetTy) const
{
    std::unordered_map<const GenericType*, Type*> replaceTable;
    auto res = MatchTypePattern(*this, targetTy, replaceTable);
    return {res, replaceTable};
}

void Type::VisitTypeRecursively(const std::function<bool(const Type&)>& visitor) const
{
    if (visitor(*this)) {
        for (auto ty : argTys) {
            ty->VisitTypeRecursively(visitor);
        }
    }
}

std::vector<ClassType*> BuiltinType::GetSuperTypesRecusively(CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited)
{
    std::vector<ClassType*> inheritanceList;
    for (const auto& extend : GetApplicableExtends(builder, visited)) {
        for (auto interface : extend.extendDef->GetImplementedInterfaceTys()) {
            auto instantiated = StaticCast<ClassType*>(
                ReplaceRawGenericArgType(*interface, extend.genericTypeMap, builder));
            GetAllInstantiatedParentType(*instantiated, builder, inheritanceList, visited);
        }
    }
    return inheritanceList;
}

const std::vector<ExtendDef*>& BuiltinType::GetDeclaredExtends(CHIRBuilder* builder) const
{
    if (!IsModal()) {
        return extends;
    }
    return GetDataType(*builder)->GetDeclaredExtends(builder);
}

void BuiltinType::AddExtend(ExtendDef& extend)
{
    extends.emplace_back(&extend);
}

std::vector<Function*> BuiltinType::GetExtendMethods() const
{
    std::vector<Function*> methods;
    for (auto def : extends) {
        auto funcs = def->GetMethods();
        methods.insert(methods.end(), funcs.begin(), funcs.end());
    }
    return methods;
}

std::vector<Function*> BuiltinType::GetDeclareAndExtendMethods(CHIRBuilder& builder) const
{
    std::vector<Function*> methods;
    for (const auto& extend : GetApplicableExtends(builder)) {
        auto functions = extend.extendDef->GetMethods();
        methods.insert(methods.end(), functions.begin(), functions.end());
    }
    return methods;
}

Function* BuiltinType::GetExpectedFunc(const std::string& funcName, FuncType& funcType, bool isStatic,
    std::vector<Type*>& funcInstTypeArgs, CHIRBuilder& builder, bool checkAbstractMethod)
{
    for (const auto& extend : GetApplicableExtends(builder)) {
        auto func = extend.extendDef->GetExpectedFunc(
            funcName, funcType, isStatic, extend.genericTypeMap, funcInstTypeArgs, builder, checkAbstractMethod);
        if (func != nullptr && func->Get<WrappedRawMethod>() == nullptr) {
            return func;
        }
    }
    return nullptr;
}

std::vector<ClassType*> BuiltinType::GetSuperTypes(CHIRBuilder& builder) const
{
    std::vector<ClassType*> superTypes;
    for (const auto& extend : GetApplicableExtends(builder)) {
        for (auto interface : extend.extendDef->GetImplementedInterfaceTys()) {
            superTypes.emplace_back(StaticCast<ClassType*>(
                ReplaceRawGenericArgType(*interface, extend.genericTypeMap, builder)));
        }
    }
    return superTypes;
}

static bool TupleTypeIsEqualOrSub(const TupleType& subType, const TupleType& parentType, CHIRBuilder& builder)
{
    auto thisTupleArgs = subType.GetElementTypes();
    auto parentTupleArgs = parentType.GetElementTypes();
    if (thisTupleArgs.size() != parentTupleArgs.size()) {
        return false;
    }
    for (size_t i = 0; i < thisTupleArgs.size(); ++i) {
        if (!thisTupleArgs[i]->IsEqualOrSubTypeOf(*parentTupleArgs[i], builder)) {
            return false;
        }
    }
    return true;
}

static bool FuncTypeIsEqualOrSub(const FuncType& subType, const FuncType& parentType, CHIRBuilder& builder)
{
    if (subType.IsCFunc() != parentType.IsCFunc()) {
        return false;
    }
    if (subType.HasVarArg() != parentType.HasVarArg()) {
        return false;
    }
    auto thisParamTypes = subType.GetParamTypes();
    auto parentParamTypes = parentType.GetParamTypes();
    if (thisParamTypes.size() != parentParamTypes.size()) {
        return false;
    }
    for (size_t i = 0; i < thisParamTypes.size(); ++i) {
        if (!parentParamTypes[i]->IsEqualOrSubTypeOf(*thisParamTypes[i], builder)) {
            return false;
        }
    }
    return subType.GetReturnType()->IsEqualOrSubTypeOf(*parentType.GetReturnType(), builder);
}

static const ClassType* GetAutoEnvGenericBase(ClassType& type, CHIRBuilder& builder)
{
    CJC_ASSERT(type.IsAutoEnv());
    if (type.IsAutoEnvGenericBase()) {
        return &type;
    }
    return GetAutoEnvGenericBase(*type.GetSuperClassTy(&builder), builder);
}

static FuncType* ConvertClosureTypeToFuncType(ClassType& closureType, CHIRBuilder& builder)
{
    auto typeArgs = GetAutoEnvGenericBase(closureType, builder)->GetGenericArgs();
    CJC_ASSERT(!typeArgs.empty());
    auto retType = typeArgs.back();
    typeArgs.pop_back();
    return builder.GetType<FuncType>(typeArgs, retType);
}

static bool ClosureTypeIsEqualOrSub(ClassType& subType, ClassType& parentType, CHIRBuilder& builder)
{
    auto subFuncType = ConvertClosureTypeToFuncType(subType, builder);
    auto parentFuncType = ConvertClosureTypeToFuncType(parentType, builder);
    return FuncTypeIsEqualOrSub(*subFuncType, *parentFuncType, builder);
}

bool Type::SatisfyCType() const
{
    // same logical with `AST::Ty::IsMetCType`
    auto builtinCType = (kind >= TYPE_INT8 && kind <= TYPE_UNIT) || kind == TYPE_CPOINTER || kind == TYPE_CSTRING;
    auto isCStruct = (kind == TYPE_STRUCT) && StaticCast<const StructType*>(this)->GetStructDef()->IsCStruct();
    auto varrayMeetCondition =
        (kind == TYPE_VARRAY) && StaticCast<const VArrayType*>(this)->GetElementType()->SatisfyCType();
    return builtinCType || isCStruct || IsCFunc() || varrayMeetCondition;
}

bool Type::IsEqualOrSubTypeOf(const Type& parentType, CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    /**
     *  there may be an unresolvable inheritance relationship:
     *  interface I<T> {}
     *  abstract class C<T> {}
     *  extend<T> C<T> <: I<T> where T <: I<T> {}
     *  class D <: C<D> {}
     *  main() {0}
     *
     *  if you want to know if class D is sub type of I<D>, that will be a disaster, because
     *  parent type of class D is C<D>, and in `extend<T> C<T> <: I<T>`, interface I is class C's parent type,
     *  so you only need to know if `C<D> <: I<D>` satisfy generic constraints which `T <: I<T>`, then you need to
     *  compute if the `T` can be class D, that means you have to know if class D is sub type of I<D>, tail bites head.
     *  so we need to check if the sub type and parent type have been visited, if visited, we don't think they have a
     *  parent-child relationship and Sema does the same
     */
    std::set<std::pair<const Type*, const Type*>> empty;
    visited = visited ? visited : &empty;
    if (!visited->emplace(this, &parentType).second) {
        return false;
    }
    if (!this->GetModalInfo().IsEqualOrSubModal(parentType.GetModalInfo())) {
        return false;
    }
    if (this->IsRef() && parentType.IsRef()) {
        auto subBaseType = StaticCast<const RefType*>(this)->GetBaseType();
        auto parentBaseType = StaticCast<const RefType&>(parentType).GetBaseType();
        return subBaseType->IsEqualOrSubTypeOf(*parentBaseType, builder, visited);
    }
    auto thisDeref = this->StripAllRefs()->GetDataType(builder);
    auto parentDeref = parentType.StripAllRefs()->GetDataType(builder);
    // we can't think class-A and class-A& is equal
    if ((this->IsRef() || parentType.IsRef()) && (thisDeref == parentDeref)) {
        return false;
    }
    // Nothing type is all types' sub type, Any type is all types' parent type
    if (thisDeref == parentDeref || thisDeref->IsNothing() || parentDeref->IsAny()) {
        return true;
    }
    // invalid type shouldn't be compared, just return false
    // if parent type is generic type, that means it can be any type, even if it has upper bounds
    if (thisDeref->IsInvalid() || parentDeref->IsInvalid() || parentDeref->IsGeneric()) {
        return false;
    }
    if (thisDeref->IsGeneric()) {
        // Upper bounds form an intersection: any one bound can prove the requested supertype.
        // With no bounds, no such relation is established (identity and Any were handled above).
        for (auto upperBound : StaticCast<GenericType*>(thisDeref)->GetUpperBounds()) {
            // Failed or cyclic alternatives must not affect the proof through another bound.
            auto path = *visited;
            if (upperBound->StripAllRefs()->IsEqualOrSubTypeOf(*parentDeref, builder, &path)) {
                return true;
            }
        }
        return false;
    }
    if (parentDeref->IsCType()) {
        // CType membership is structural for concrete types; generic bounds were checked above.
        return this->SatisfyCType();
    }
    if (IsExpectedCustomType(*parentDeref, Cangjie::CORE_PACKAGE_NAME, std::string(Cangjie::COPY_NAME))) {
        // Primitive and compound Copyable types need no nominal interface declaration.
        return thisDeref->IsCopyable(builder);
    }
    if (thisDeref->IsTuple()) {
        if (!parentDeref->IsTuple()) {
            return false;
        }
        return TupleTypeIsEqualOrSub(
            *StaticCast<TupleType*>(thisDeref), *StaticCast<TupleType*>(parentDeref), builder);
    }
    if (thisDeref->IsFunc()) {
        if (!parentDeref->IsFunc()) {
            return false;
        }
        return FuncTypeIsEqualOrSub(
            *StaticCast<FuncType*>(thisDeref), *StaticCast<FuncType*>(parentDeref), builder);
    }
    if (thisDeref->IsAutoEnv()) {
        if (!parentDeref->IsAutoEnv()) {
            return false;
        }
        return ClosureTypeIsEqualOrSub(
            *StaticCast<ClassType*>(thisDeref), *StaticCast<ClassType*>(parentDeref), builder);
    }
    std::vector<ClassType*> allParents;
    if (auto builtinType = DynamicCast<BuiltinType*>(thisDeref)) {
        allParents = builtinType->GetSuperTypesRecusively(builder, visited);
    } else if (auto customType = DynamicCast<CustomType*>(thisDeref)) {
        allParents = customType->GetSuperTypesRecusively(builder, visited);
    }
    for (auto pTy : allParents) {
        if (pTy == parentDeref) {
            return true;
        } else if (auto res = parentDeref->CalculateGenericTyMapping(*pTy); res.first) {
            // we need to remove this `if` after new ir checker merged
            return true;
        }
    }
    return false;
}

bool Type::IsEqualOrInstantiatedTypeOf(const Type& genericRelatedType, CHIRBuilder& builder,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    if (this == &genericRelatedType) {
        return true;
    }
    auto res = genericRelatedType.CalculateGenericTyMapping(*this);
    if (!res.first) {
        return false;
    }
    for (auto& it : res.second) {
        if (!it.second->SatisfyGenericConstraints(*it.first, builder, res.second, visited)) {
            return false;
        }
    }
    return true;
}

bool Type::SatisfyGenericConstraints(const GenericType& type, CHIRBuilder& builder,
    const std::unordered_map<const GenericType*, Type*>& instMap,
    std::set<std::pair<const Type*, const Type*>>* visited) const
{
    for (auto upperBound : type.GetUpperBounds()) {
        std::set<std::pair<const Type*, const Type*>> visited2;
        if (visited != nullptr) {
            visited2 = *visited;
        }
        if (!IsEqualOrSubTypeOf(*ReplaceRawGenericArgType(*upperBound, instMap, builder), builder, &visited2)) {
            return false;
        }
    }
    return true;
}

bool Type::CanBeInherited() const
{
    auto customType = DynamicCast<CustomType*>(this);
    if (customType == nullptr) {
        return false;
    }
    return customType->GetCustomTypeDef()->CanBeInherited();
}

bool Type::IsValueType() const
{
    return IsPrimitive() || IsEnum() || IsTuple() || IsStruct() ||
        IsVArray() || IsCPointer() || IsCString() || IsFunc();
}

bool Type::IsValueOrGenericType() const
{
    return IsValueType() || IsGeneric();
}

bool Type::IsReferenceType() const
{
    return IsClassOrArray() || IsBox() || IsThis();
}

Type* Type::GetDataType(CHIRBuilder& builder) const
{
    return builder.WithModal(const_cast<Type*>(this), ModalInfo());
}

ModalInfo::ModalInfo() : local(Mode::NONE)
{
}

ModalInfo::ModalInfo(Mode local) : local(local)
{
}

Mode ModalInfo::Local() const
{
    return local;
}

bool ModalInfo::operator==(const ModalInfo& other) const
{
    return local == other.local;
}

bool ModalInfo::operator!=(const ModalInfo& other) const
{
    return local != other.local;
}

bool ModalInfo::IsSubModal(const ModalInfo& other) const
{
    auto thisLocal = Local();
    auto otherLocal = other.Local();
    return (thisLocal == Mode::NONE && otherLocal == Mode::MAYBE) ||
           (thisLocal == Mode::MUST && otherLocal == Mode::MAYBE);
}

bool ModalInfo::IsEqualOrSubModal(const ModalInfo& other) const
{
    return *this == other || IsSubModal(other);
}

std::string ModalInfo::ToString() const
{
    switch (local) {
        case Mode::NONE:
            return "@~local";
        case Mode::MAYBE:
            return "@local?";
        case Mode::MUST:
            return "@local!";
        default:
            CJC_ABORT();
            return "";
    }
}
} // namespace Cangjie::CHIR
