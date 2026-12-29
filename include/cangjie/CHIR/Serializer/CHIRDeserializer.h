// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_CHIR_SERIALIZER_DESERIALIZER_H
#define CANGJIE_CHIR_SERIALIZER_DESERIALIZER_H

#include "cangjie/CHIR/CHIR.h"
#include "cangjie/CHIR/IR/CHIRBuilder.h"

#include <string>

namespace Cangjie::CHIR {
class PluginAnnotationNames;

class CHIRDeserializer {
    class CHIRDeserializerImpl;

public:
    static bool Deserialize(const std::string& fileName, Cangjie::CHIR::CHIRBuilder& chirBuilder, ToCHIR::Phase& phase,
        bool compilePlatform = false);
    static bool Deserialize(uint8_t* data, int64_t size, CHIRBuilder& chirBuilder,
        const PluginAnnotationNames* pluginNames = nullptr);

private:
    explicit CHIRDeserializer()
    {
    }
};

} // namespace Cangjie::CHIR

#endif
