// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file declares what the .cjo writer serializes for the common part of a
 * CJMP package, shared between the writer and the Sema linkage analysis.
 */

#ifndef CANGJIE_AST_COMMONPARTSERIALIZATION_H
#define CANGJIE_AST_COMMONPARTSERIALIZATION_H

#include "cangjie/AST/Node.h"

namespace Cangjie::AST {
/**
 * Whether the .cjo writer serializes the definition of @p decl in the common part.
 * Mirrors ASTWriter::ShouldAlwaysExport/NeedToExportDecl: an extend is always
 * exported for the common part unless it is matched with a specific
 * implementation or already marked doNotExport.
 */
inline bool IsCommonPartExtendSerialized(const Decl& decl, bool serializingCommon)
{
    return serializingCommon && decl.astKind == ASTKind::EXTEND_DECL && !decl.doNotExport &&
        !decl.IsCommonMatchedWithSpecific();
}
} // namespace Cangjie::AST

#endif // CANGJIE_AST_COMMONPARTSERIALIZATION_H
