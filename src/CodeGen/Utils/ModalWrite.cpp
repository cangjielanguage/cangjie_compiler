// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "Utils/ModalWrite.h"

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

/// Walks \p path from \p rootType down to the field that is written. Returns false when the path
/// leaves the nominal-type world (e.g. through a not-yet-instantiated generic member).
///
/// \p result.ownerModal is the modal of the object that *physically* stores the written field.
/// Struct members are stored inline, so walking into them does not move the storage even when
/// their semantic modal was reset by `demode`: a `d: W` (demode) struct member of a `local!`
/// holder still physically lives inside the holder. Only a reference-typed member dereferences
/// into another object, moving the physical storage to its pointee's object.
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
            // Reference-typed member: everything below it physically lives in the pointee's
            // object, whose modal decides whether that object is on the heap.
            physicalOwnerModal = nextType->GetModalInfo();
        }
        current = static_cast<const CustomType*>(nextType);
    }
    return false;
}

/// Classifies a write whose base object is a RawArray.
ModalWriteKind ClassifyRawArrayElementWrite(const RawArrayType& objectType, CHIRBuilder& chirBuilder)
{
    // A heap array's element slots are ordinary heap->heap edges: the ordinary barrier
    // already keeps the referents alive and updates them on move.
    if (!objectType.IsLocalRegion(chirBuilder)) {
        return ModalWriteKind::NONE;
    }

    const Type* element = objectType.GetElementType();
    auto elementDataType = element != nullptr ? element->StripAllRefs() : nullptr;
    if (elementDataType == nullptr) {
        return ModalWriteKind::NONE;
    }
    // A Copyable element contains no references, so it cannot create a cross-boundary
    // *ref* edge (e.g. RawArray<UInt8> backing a String, or an all-value tuple).
    if (elementDataType->IsCopyable(chirBuilder)) {
        return ModalWriteKind::NONE;
    }
    // Otherwise the element slot may end up holding a heap object while the array itself
    // lives in the local region: the region->heap edge must be registered, so the
    // maybe-local barrier is required. (When the value is itself local, the runtime
    // barrier stores directly without registering, so the local->local case stays cheap.)
    return ModalWriteKind::MAYBE_LOCAL;
}

/// Classifies a write into an instance member variable of a nominal type (the store's
/// base object is a class/struct/enum instance and \p path names the written field).
ModalWriteKind ClassifyInstanceMemberWrite(
    CHIRBuilder& builder, const CustomType& rootType, const std::vector<uint64_t>& path)
{
    FinalMember member;
    if (!ResolveFinalMember(rootType, path, builder, member)) {
        return ModalWriteKind::NONE;
    }

    // A reference-typed member is modelled as RefType(T @m), i.e. the modal sits on the pointee
    // rather than on the RefType wrapper, so the refs have to be stripped before the modal is
    // readable. (For a non-reference member such as `Int64 @local?` the modal is on the type
    // itself, and stripping is a no-op.)
    auto memberDataType = member.memberType->StripAllRefs();
    if (memberDataType == nullptr) {
        return ModalWriteKind::NONE;
    }
    // A `Copyable` field contains no references, so it cannot create a cross-boundary *ref*
    // edge. An opaque non-ref write into a local owner still needs MaybeLocalWriteGeneric:
    // WriteGeneric rejects local objects.
    if (memberDataType->IsCopyable(builder)) {
        return member.ownerModal.Local() == CHIR::Mode::NONE ? ModalWriteKind::NONE
            : ModalWriteKind::MAYBE_LOCAL;
    }

    if (member.isDemode) {
        // A demoded field is always `~local`, so the value being stored is known to be on the
        // heap. Only the owner's modal decides whether this can be a `region -> heap` edge:
        // an owner whose modal is NONE is provably on the heap (a region object can only be
        // typed `local!`/`local?`, never `~local`), so `heap -> heap` needs no extra work.
        return member.ownerModal.Local() == CHIR::Mode::NONE ? ModalWriteKind::NONE
                                                             : ModalWriteKind::DEMODE;
    }

    auto ownerDegree = member.ownerModal.Local();
    auto memberDegree = memberDataType->GetModalInfo().Local();
    // gcwrite.ref (MCC_WriteRefField) stores directly for non-heap owners, so a proven
    // local! -> local! write can take the plain barrier. A generic-related non-ref member
    // (e.g. field type `T`) has no static layout: the write is dispatched to gcwrite.generic
    // at runtime, which rejects local objects, so it must keep the maybe-local barrier.
    bool dispatchedOnRuntimeRefness = !member.memberType->IsRef() && memberDataType->IsGenericRelated();
    if (ownerDegree == CHIR::Mode::NONE) {
        // The field is physically stored in an object on the heap, so no region -> heap edge
        // can be created here regardless of the value's modal.
        return ModalWriteKind::NONE;
    }
    if (memberDegree == CHIR::Mode::NONE) {
        // The value is provably on the heap (its semantic modal is ~local, e.g. inherited
        // through a demode ancestor; bare unmodal types -- including bare generic `T` -- are
        // heap-only by the type system's modal discipline), while the physical owner is a
        // local-region object: a region -> heap edge that must be registered, which is what
        // the demode barrier does. Generic members that DO carry a modal (`T @local!` /
        // `T @local?`) get Mode::MUST/MAYBE here and fall through to the maybe-local rules
        // below; their unsized layout is dispatched at runtime (EmitOpaqueFieldWriteBarrier).
        return ModalWriteKind::DEMODE;
    }
    if (ownerDegree == CHIR::Mode::MUST && memberDegree == CHIR::Mode::MUST && !dispatchedOnRuntimeRefness) {
        return ModalWriteKind::NONE;
    }
    return ModalWriteKind::MAYBE_LOCAL;
}
} // namespace

ModalWriteKind CodeGen::ClassifyModalWrite(CHIRBuilder& builder, const Expression& store)
{
    const Type* objectType = nullptr;
    const std::vector<uint64_t>* path = nullptr;
    if (!ResolveMemberStore(store, objectType, path)) {
        return ModalWriteKind::NONE;
    }
    if (objectType->IsVArray()) {
        // VArray elements are restricted to value types,
        // so IsCopyable() is always true and IsLocalRegion() always false.
        return ModalWriteKind::NONE;
    }
    if (objectType->IsRawArray()) {
        return ClassifyRawArrayElementWrite(*StaticCast<const RawArrayType*>(objectType), builder);
    }
    if (objectType->IsNominal()) {
        return ClassifyInstanceMemberWrite(builder, *static_cast<const CustomType*>(objectType), *path);
    }
    // Any other base kind (e.g. a generic receiver) has no member layout addressable by path
    // and creates no region -> heap edge through this store.
    return ModalWriteKind::NONE;
}
