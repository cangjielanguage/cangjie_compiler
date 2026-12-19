// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "Utils/ModalWrite.h"

#include <unordered_set>

#include "Base/CGTypes/CGType.h"
#include "CGModule.h"
#include "cangjie/CHIR/IR/CHIRBuilder.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"

using namespace Cangjie;
using namespace Cangjie::CHIR;
using namespace Cangjie::CodeGen;

namespace {
/// The field that a store actually writes, after walking the full field path. Mirrors the
/// per-level walk in CustomType::GetInstMemberTypeByPathCheckingReadOnly, but also tracks the
/// modal of the object that *directly* owns the final field -- which matters for nested paths
/// where an intermediate `demode` member resets the modal back to `~local` (heap).
struct FinalMember {
    /// Modal of the object that directly owns the written field. For `o.inner.data` this is the
    /// modal of `o.inner`, not of `o`.
    CHIR::ModalInfo ownerModal;
    /// Effective type of the written field (its modal already applied).
    const Type* memberType = nullptr;
    /// Whether the written field is declared `demode`.
    bool isDemode = false;
};

/// Resolves the object type a store writes into, together with the field path, for the two
/// shapes CodeGen can emit a member write barrier for:
///   - StoreElementRef(value, location, path)
///   - Store(value, %p) where %p = GetElementRef(location, path)
/// Returns false when \p expr is not a store to an instance member variable.
bool ResolveMemberStore(const Expression& expr, const Type*& objectType, const std::vector<uint64_t>*& path)
{
    const Value* location = nullptr;
    if (auto storeElemRef = DynamicCast<const StoreElementRef*>(&expr)) {
        location = storeElemRef->GetBase();
        path = &storeElemRef->GetPath();
    } else if (auto store = DynamicCast<const Store*>(&expr)) {
        auto localVar = DynamicCast<const LocalVar*>(store->GetLocation());
        if (localVar == nullptr) {
            return false;
        }
        auto getElemRef = DynamicCast<const GetElementRef*>(localVar->GetExpr());
        if (getElemRef == nullptr) {
            return false;
        }
        location = getElemRef->GetBase();
        path = &getElemRef->GetPath();
    } else {
        return false;
    }

    if (location == nullptr || path->empty()) {
        return false;
    }
    auto locationType = location->GetType();
    if (locationType == nullptr || !locationType->IsRef()) {
        return false;
    }
    objectType = locationType->StripAllRefs();
    return objectType != nullptr;
}

/// Walks \p path down to the written field, returning false when it leaves the nominal-type
/// world. Struct members are stored inline, so the physical owner modal stays unchanged even
/// through a `demode` member; only a reference member moves storage to its pointee.
bool ResolveFinalMember(
    const CustomType& rootType, const std::vector<uint64_t>& path, CHIRBuilder& builder, FinalMember& result)
{
    auto current = &rootType;
    auto physicalOwnerModal = rootType.GetModalInfo();
    for (size_t i = 0; i < path.size(); ++i) {
        auto def = current->GetCustomTypeDef();
        if (def == nullptr) {
            return false;
        }
        // NOTE: GetAllInstanceVars() returns by value, so nothing may point into it.
        auto instanceVars = def->GetAllInstanceVars();
        auto memberTys = const_cast<CustomType*>(current)->GetInstantiatedMemberTys(builder);
        auto index = path[i];
        if (index >= instanceVars.size() || index >= memberTys.size()) {
            return false;
        }

        if (i + 1 == path.size()) {
            result.ownerModal = physicalOwnerModal;
            result.memberType = memberTys[index];
            result.isDemode = instanceVars[index].TestAttr(Attribute::DEMODE);
            return result.memberType != nullptr;
        }

        auto memberTy = memberTys[index];
        auto nextType = memberTy->StripAllRefs();
        if (nextType == nullptr || !nextType->IsNominal()) {
            return false;
        }
        if (memberTy->IsRef()) {
            // Fields below a reference member physically live in the pointee object.
            physicalOwnerModal = nextType->GetModalInfo();
        }
        current = static_cast<const CustomType*>(nextType);
    }
    return false;
}

/// Classifies a write whose base object is a RawArray.
ModalWriteKind ClassifyRawArrayElementWrite(const RawArrayType& objectType, CHIRBuilder& chirBuilder)
{
    // Heap arrays create no region->heap edge.
    if (!objectType.IsLocalRegion(chirBuilder)) {
        return ModalWriteKind::NONE;
    }

    const Type* element = objectType.GetElementType();
    auto elementDataType = element != nullptr ? element->StripAllRefs() : nullptr;
    if (elementDataType == nullptr) {
        return ModalWriteKind::NONE;
    }
    // Copyable elements contain no references.
    if (elementDataType->IsCopyable(chirBuilder)) {
        return ModalWriteKind::NONE;
    }
    return ModalWriteKind::MAYBE_LOCAL;
}

bool MayHoldHeapRef(const Type& type, CHIRBuilder& builder, CGModule& cgMod,
    std::unordered_set<const Type*>& visiting);

bool StructMayHoldHeapRef(const CustomType& type, CHIRBuilder& builder, CGModule& cgMod,
    std::unordered_set<const Type*>& visiting)
{
    auto def = type.GetCustomTypeDef();
    if (def == nullptr) {
        return true;
    }
    auto instanceVars = def->GetAllInstanceVars();
    auto memberTys = const_cast<CustomType&>(type).GetInstantiatedMemberTys(builder);
    if (instanceVars.size() != memberTys.size()) {
        return true;
    }
    for (size_t i = 0; i < memberTys.size(); ++i) {
        if (instanceVars[i].TestAttr(Attribute::DEMODE) || MayHoldHeapRef(*memberTys[i], builder, cgMod, visiting)) {
            return true;
        }
    }
    return false;
}

bool EnumPayloadsMayHoldHeapRef(const EnumType& type, CHIRBuilder& builder, CGModule& cgMod,
    std::unordered_set<const Type*>& visiting)
{
    auto modal = type.GetModalInfo();
    for (const auto& ctorInfo : type.GetConstructorInfos(builder)) {
        if (ctorInfo.funcType == nullptr) {
            return true;
        }
        for (auto* paramTy : ctorInfo.funcType->GetParamTypes()) {
            if (paramTy == nullptr) {
                return true;
            }
            auto effectiveTy = builder.WithModal(paramTy, modal);
            if (MayHoldHeapRef(*effectiveTy, builder, cgMod, visiting)) {
                return true;
            }
        }
    }
    return false;
}

bool TupleOrVArrayMayHoldHeapRef(const Type& type, CHIRBuilder& builder, CGModule& cgMod,
    std::unordered_set<const Type*>& visiting)
{
    std::vector<Type*> elements;
    if (type.IsTuple()) {
        elements = StaticCast<const TupleType&>(type).GetElementTypes();
    } else {
        elements.emplace_back(StaticCast<const VArrayType&>(type).GetElementType());
    }
    for (auto* elem : elements) {
        if (elem == nullptr) {
            return true;
        }
        auto effectiveElem = builder.WithModal(elem, type.GetModalInfo());
        if (MayHoldHeapRef(*effectiveElem, builder, cgMod, visiting)) {
            return true;
        }
    }
    return false;
}

/// Returns true when a value of \p type may contain a reference slot that is not provably
/// local, so writing it into a local-region object needs the maybe-local barrier. Results
/// are cached per interned CHIR type in the CGContext.
bool MayHoldHeapRef(const Type& type, CHIRBuilder& builder, CGModule& cgMod,
    std::unordered_set<const Type*>& visiting)
{
    const Type* base = type.StripAllRefs();
    if (base == nullptr) {
        return true;
    }
    // Uninstantiated generic types and `This` cannot be proven reference-free, and must be
    // handled before materializing a CGType (CGThisType has no LLVM type).
    if (base->IsGeneric() || base->IsThis()) {
        return true;
    }
    auto& cgCtx = cgMod.GetCGContext();
    bool cachedResult = false;
    if (cgCtx.TryGetMayHoldHeapRef(base, cachedResult)) {
        return cachedResult;
    }
    if (!visiting.insert(base).second) {
        // A cycle cannot be resolved from partially visited types; stay conservative.
        return true;
    }
    const CGType* cgType = CGType::GetOrCreate(cgMod, base);
    bool result = true;
    if (cgType->IsReference() || cgType->IsOptionLikeRef()) {
        result = base->GetModalInfo().Local() != CHIR::Mode::MUST;
    } else if (base->IsCopyable(builder) || base->IsCPointer() || base->IsCFunc() || base->IsCString() ||
               base->IsNumericLike() || base->IsBoolean() || base->IsRune() || base->IsUnit() ||
               base->IsNothing()) {
        result = false;
    } else if (base->IsStruct()) {
        result = StructMayHoldHeapRef(StaticCast<const CustomType&>(*base), builder, cgMod, visiting);
    } else if (base->IsEnum()) {
        result = EnumPayloadsMayHoldHeapRef(StaticCast<const EnumType&>(*base), builder, cgMod, visiting);
    } else if (base->IsTuple() || base->IsVArray()) {
        result = TupleOrVArrayMayHoldHeapRef(*base, builder, cgMod, visiting);
    } else if (base->IsFunc()) {
        result = base->GetModalInfo().Local() != CHIR::Mode::MUST;
    }
    visiting.erase(base);
    cgCtx.CacheMayHoldHeapRef(base, result);
    return result;
}

/// Classifies a write into an instance member variable of a class/struct/enum instance.
ModalWriteKind ClassifyInstanceMemberWrite(
    CHIRBuilder& builder, CGModule& cgMod, const CustomType& rootType, const std::vector<uint64_t>& path)
{
    FinalMember member;
    if (!ResolveFinalMember(rootType, path, builder, member)) {
        return ModalWriteKind::NONE;
    }

    // A reference-typed member is modelled as RefType(T @m): the modal is on the pointee,
    // so strip refs before reading it.
    auto memberDataType = member.memberType->StripAllRefs();
    if (memberDataType == nullptr) {
        return ModalWriteKind::NONE;
    }
    // Copyable fields contain no references; a local owner still needs maybe-local because
    // the generic write path rejects local objects.
    if (memberDataType->IsCopyable(builder)) {
        return member.ownerModal.Local() == CHIR::Mode::NONE ? ModalWriteKind::NONE
            : ModalWriteKind::MAYBE_LOCAL;
    }

    if (member.isDemode) {
        // A demode field always holds a heap value; only a local owner needs the barrier.
        return member.ownerModal.Local() == CHIR::Mode::NONE ? ModalWriteKind::NONE
                                                             : ModalWriteKind::DEMODE;
    }

    auto ownerDegree = member.ownerModal.Local();
    auto memberDegree = memberDataType->GetModalInfo().Local();
    if (ownerDegree == CHIR::Mode::NONE) {
        // The owner lives on the heap, so no region->heap edge is created.
        return ModalWriteKind::NONE;
    }
    if (memberDegree == CHIR::Mode::NONE) {
        // The value is on the heap while the owner is local: a region->heap edge.
        return ModalWriteKind::DEMODE;
    }
    // A generic-related non-ref member has no static layout; its runtime dispatch may use
    // gcwrite.generic, which rejects local objects, so it keeps the maybe-local barrier.
    bool dispatchedOnRuntimeRefness = !member.memberType->IsRef() && memberDataType->IsGenericRelated();
    if (!dispatchedOnRuntimeRefness && ownerDegree == CHIR::Mode::MUST && memberDegree == CHIR::Mode::MUST) {
        // The plain barrier does not scan written slots: use it only when every slot is
        // provably local. Reference members with MUST modal satisfy this as well.
        std::unordered_set<const Type*> visiting;
        if (!MayHoldHeapRef(*memberDataType, builder, cgMod, visiting)) {
            return ModalWriteKind::NONE;
        }
    }
    return ModalWriteKind::MAYBE_LOCAL;
}
} // namespace

ModalWriteKind CodeGen::ClassifyModalWrite(CHIRBuilder& builder, CGModule& cgMod, const Expression& store)
{
    const Type* objectType = nullptr;
    const std::vector<uint64_t>* path = nullptr;
    if (!ResolveMemberStore(store, objectType, path)) {
        return ModalWriteKind::NONE;
    }
    if (objectType->IsVArray()) {
        // VArray elements are value types and never in a local region.
        return ModalWriteKind::NONE;
    }
    if (objectType->IsRawArray()) {
        return ClassifyRawArrayElementWrite(*StaticCast<const RawArrayType*>(objectType), builder);
    }
    if (objectType->IsNominal()) {
        return ClassifyInstanceMemberWrite(builder, cgMod, *static_cast<const CustomType*>(objectType), *path);
    }
    return ModalWriteKind::NONE;
}
