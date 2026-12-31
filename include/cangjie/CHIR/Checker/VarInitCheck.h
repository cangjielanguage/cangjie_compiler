// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_CHIR_CHECKER_VAR_INIT_CHECK_H
#define CANGJIE_CHIR_CHECKER_VAR_INIT_CHECK_H

#include "cangjie/CHIR/Analysis/MaybeInitAnalysis.h"
#include "cangjie/CHIR/Analysis/MaybeUninitAnalysis.h"
#include "cangjie/CHIR/Utils/CHIRCasting.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Package.h"

namespace Cangjie::CHIR {

class VarInitCheck {
public:
    explicit VarInitCheck(DiagnosticEngine& diag);

    void RunOnPackage(const Package* package, size_t threadNum);

    void RunOnFunc(const Function* func);

private:
    // ================================================================= //
    void UseBeforeInitCheck(
        const Function* func, const ConstructorInitInfo* ctorInitInfo, const std::vector<MemberVarInfo>& members) const;

    bool CheckLocalVarUseBeforeInit(const MaybeUninitDomain& state, const Expression& expr) const;

    void CheckMemberUseBeforeInit(const MaybeUninitDomain& state, const Function& func, const Expression& expr,
        const std::vector<MemberVarInfo>& members) const;

    void CheckThisValueUse(const MaybeUninitDomain& state, const Function& initFunc, const Expression& expr) const;

    void CheckConstructorExit(const MaybeUninitDomain& state, const Function& func, const Expression& exit,
        const std::vector<MemberVarInfo>& members) const;

    void CheckStoreToUninitedCustomDefMember(const MaybeUninitDomain& state, const Function* func,
        const StoreElementRef* store, const std::vector<MemberVarInfo>& members) const;

    void AddMaybeInitedPosNote(
        DiagnosticBuilder& builder, const std::string& identifier, const std::set<unsigned>& maybeInitedPos) const;

    void CheckUninitedDefMember(const MaybeUninitDomain& state, const Expression* expr,
        const std::vector<MemberVarInfo>& members, size_t index, bool onlyCheckSuper = false) const;

    void RaiseUninitedDefMemberError(const MaybeUninitDomain& state, const Function* func,
        const std::vector<MemberVarInfo>& members, const std::vector<size_t>& uninitedMemberIdx) const;

    // ================================================================= //
    void ReassignInitedLetVarCheck(const Function* func, const ConstructorInitInfo* ctorInitInfo,
        const std::vector<MemberVarInfo>& members) const;

    void CheckStoreToInitedCustomDefMember(const MaybeInitDomain& state, const Function* func,
        const StoreElementRef* store, const std::vector<MemberVarInfo>& members) const;

private:
    DiagnosticEngine& diag;
};

} // namespace Cangjie::CHIR

#endif
