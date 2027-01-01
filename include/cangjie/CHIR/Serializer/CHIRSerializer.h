// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_CHIR_SERIALIZER_CHIRSERIALIZER_H
#define CANGJIE_CHIR_SERIALIZER_CHIRSERIALIZER_H

#include "cangjie/CHIR/CHIR.h"
#include "cangjie/CHIR/IR/Package.h"

#include <string>
#include <flatbuffers/detached_buffer.h>

namespace Cangjie::CHIR {

class PluginAnnotationNames;

class CHIRSerializer {
    class CHIRSerializerImpl;
public:
    static void Serialize(const Package& package, const std::string filename, ToCHIR::Phase phase);
    static flatbuffers::DetachedBuffer Serialize(const Package& package,
        PluginAnnotationNames* pluginNames = nullptr);
};

} // namespace Cangjie::CHIR

#endif
