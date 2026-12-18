// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_UTILS_WINDOWS_PATH_H
#define CANGJIE_UTILS_WINDOWS_PATH_H

#include <cstddef>

namespace Cangjie::Utils {
// Both Win32 path APIs exclude the terminator on success. A full buffer indicates truncation.
constexpr bool IsCompleteWindowsPath(std::size_t length, std::size_t capacity)
{
    return length != 0 && length < capacity;
}
} // namespace Cangjie::Utils
#endif
