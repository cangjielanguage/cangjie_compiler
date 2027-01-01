// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_CHIR_SERIALIZER_PLUGINANNOTATIONNAMES_H
#define CANGJIE_CHIR_SERIALIZER_PLUGINANNOTATIONNAMES_H

#include "cangjie/CHIR/IR/AnnoInfo.h"

#include <map>
#include <tuple>

namespace Cangjie::CHIR {
// The stdx plugin API exposes source names only. Keep resolved names across the
// round trip, using the annotation's source range rather than its position in
// the list (plugins can add, remove and reorder annotations).
class PluginAnnotationNames {
public:
    void Record(const std::string& factory, const CustomAnnoInstance& instance)
    {
        const auto& qualifiedName = instance.GetQualifiedAnnoClassName();
        auto key = MakeKey(factory, instance.GetAnnoClassName(), instance.GetDebugLocation());
        auto [it, inserted] = names.emplace(std::move(key), qualifiedName);
        if (!inserted && it->second != qualifiedName) {
            it->second.clear();
        }
    }

    std::string Resolve(const std::string& factory, const std::string& name, const DebugLocation& loc) const
    {
        auto it = names.find(MakeKey(factory, name, loc));
        return it == names.end() || it->second.empty() ? name : it->second;
    }

private:
    using Key = std::tuple<std::string, std::string, unsigned, unsigned, unsigned, unsigned, unsigned>;

    static Key MakeKey(const std::string& factory, const std::string& name, const DebugLocation& loc)
    {
        auto start = loc.GetBeginPos();
        auto end = loc.GetEndPos();
        return {factory, name, loc.GetFileID(), start.line, start.column, end.line, end.column};
    }

    std::map<Key, std::string> names;
};
} // namespace Cangjie::CHIR
#endif
