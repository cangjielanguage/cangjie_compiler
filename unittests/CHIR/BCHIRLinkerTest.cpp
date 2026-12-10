// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include <gtest/gtest.h>

#include "cangjie/CHIR/IR/CHIRBuilder.h"
#include "cangjie/CHIR/Interpreter/BCHIRLinker.h"

using namespace Cangjie;
using namespace Cangjie::CHIR;
using namespace Cangjie::CHIR::Interpreter;

// Every successor is local to the unlinked function. The second package also
// uses a different type-table order, so its auxiliary type cannot be copied.
TEST(BCHIRLinkerTest, ExceptionOperandsAreRelocatedAcrossPackages)
{
    std::unordered_map<unsigned int, std::string> fileNames;
    CHIRContext context(&fileNames);
    CHIRBuilder builder(context);
    std::vector<Bchir> packages(2);
    packages[0].packageName = "first";
    packages[1].packageName = "second";
    packages[0].AddType(*builder.GetBoolTy());
    packages[0].AddType(*builder.GetInt64Ty());
    packages[1].AddType(*builder.GetInt64Ty());
    packages[1].AddType(*builder.GetBoolTy());

    for (auto& package : packages) {
        Bchir::Definition def;
        // The final two instructions stand for the exception handler.
        constexpr Bchir::ByteCodeIndex handler = 16;
        def.Push(OpCode::VARRAY_GET_EXC);
        def.Push(2);
        def.Push(handler);
        def.Push(OpCode::ALLOCATE_RAW_ARRAY_EXC);
        def.Push(handler);
        def.Push(OpCode::INTRINSIC0_EXC);
        def.Push(static_cast<Bchir::ByteCodeContent>(IntrinsicKind::RAW_ARRAY_REFEQ));
        def.Push(handler);
        def.Push(OpCode::INTRINSIC1_EXC);
        def.Push(static_cast<Bchir::ByteCodeContent>(IntrinsicKind::ARRAY_GET_UNCHECKED));
        def.Push(0); // Bool in first, Int64 in second.
        def.Push(handler);
        def.Push(OpCode::INTRINSIC1_EXC);
        def.Push(static_cast<Bchir::ByteCodeContent>(IntrinsicKind::ARRAY_GET_UNCHECKED));
        def.Push(Bchir::BYTECODE_CONTENT_MAX); // Non-C element type sentinel.
        def.Push(handler);
        ASSERT_EQ(def.NextIndex(), handler);
        def.Push(OpCode::UNIT);
        def.Push(OpCode::RETURN);
        package.AddFunction(package.packageName + "_function", std::move(def));
    }

    Bchir linked;
    BCHIRLinker(linked).Run<true>(packages, GlobalOptions{});
    const auto& code = linked.GetLinkedByteCode();
    size_t checked = 0;
    for (const auto& [frame, name] : code.GetMangledNamesAnnotations()) {
        if (name != "first_function" && name != "second_function") {
            continue;
        }
        ++checked;
        // FRAME and its local-variable count precede the function body.
        const auto offset = frame + 2;
        ASSERT_GT(offset, 0);
        const auto target = offset + 16;
        EXPECT_EQ(code.Get(offset + 2), target);
        EXPECT_EQ(code.Get(offset + 4), target);
        EXPECT_EQ(code.Get(offset + 7), target);
        EXPECT_EQ(code.Get(offset + 11), target);
        EXPECT_EQ(code.Get(offset + 15), target);
        EXPECT_EQ(code.Get(offset + 1), 2);
        EXPECT_EQ(code.Get(offset + 6), static_cast<Bchir::ByteCodeContent>(IntrinsicKind::RAW_ARRAY_REFEQ));
        EXPECT_EQ(code.Get(offset + 9), static_cast<Bchir::ByteCodeContent>(IntrinsicKind::ARRAY_GET_UNCHECKED));
        auto expectedType = name == "first_function" ? static_cast<Type*>(builder.GetBoolTy()) : builder.GetInt64Ty();
        EXPECT_EQ(linked.GetTypeAt(code.Get(offset + 10)), expectedType);
        EXPECT_EQ(code.Get(offset + 14), static_cast<Bchir::ByteCodeContent>(Bchir::BYTECODE_CONTENT_MAX));
        EXPECT_EQ(code.Get(target), static_cast<Bchir::ByteCodeContent>(OpCode::UNIT));
    }
    EXPECT_EQ(checked, 2);
}

TEST(BCHIRLinkerTest, ConcreteTypesAreRelocatedWithoutDuplicatingClassMetadata)
{
    std::unordered_map<unsigned int, std::string> fileNames;
    CHIRContext context(&fileNames);
    CHIRBuilder builder(context);
    (void)builder.CreatePackage("shared");
    auto classDef = builder.CreateClass(INVALID_LOCATION, "Box", "Box", "shared", true, false);
    auto generic = builder.GetType<GenericType>("Box.T", "T");
    classDef->SetType(*builder.GetType<ClassType>(classDef, std::vector<Type*>{generic}));
    classDef->EnableAttr(Attribute::GENERIC);
    auto intBox = builder.GetType<ClassType>(classDef, std::vector<Type*>{builder.GetInt64Ty()});
    auto boolBox = builder.GetType<ClassType>(classDef, std::vector<Type*>{builder.GetBoolTy()});
    std::vector<Bchir> packages(2);
    packages[0].packageName = "first";
    packages[1].packageName = "second";
    packages[0].AddType(*intBox);
    packages[0].AddType(*boolBox);
    packages[1].AddType(*boolBox);
    packages[1].AddType(*intBox);

    for (auto& package : packages) {
        package.AddType(*builder.GetInt64Ty());
        package.AddSClass("Box", Bchir::SClassInfo{});
        Bchir::Definition def;
        def.AddMangledNameAnnotation(def.NextIndex(), "Box");
        def.Push(OpCode::ALLOCATE_CLASS);
        def.Push(0);
        def.Push(0); // No fields.
        def.AddMangledNameAnnotation(def.NextIndex(), "Box");
        def.Push(OpCode::ALLOCATE_CLASS_EXC);
        def.Push(1);
        def.Push(0); // No fields.
        def.Push(11); // Local exception handler.
        def.AddMangledNameAnnotation(def.NextIndex(), "Int64");
        def.Push(OpCode::BOX);
        def.Push(2);
        def.AddMangledNameAnnotation(def.NextIndex(), "Box");
        def.Push(OpCode::INSTANCEOF);
        def.Push(1);
        def.Push(OpCode::UNIT);
        def.Push(OpCode::RETURN);
        package.AddFunction(package.packageName + "_types", std::move(def));
    }

    Bchir linked;
    BCHIRLinker(linked).Run<true>(packages, GlobalOptions{});
    EXPECT_EQ(linked.GetTypes().size(), 3); // The same concrete types recur in both packages.
    const auto& code = linked.GetLinkedByteCode();
    size_t checked = 0;
    for (const auto& [frame, name] : code.GetMangledNamesAnnotations()) {
        if (name != "first_types" && name != "second_types") {
            continue;
        }
        ++checked;
        auto offset = frame + 2;
        auto firstTypeId = code.Get(offset + 1);
        auto secondTypeId = code.Get(offset + 4);
        auto expectedFirst = name == "first_types" ? intBox : boolBox;
        auto expectedSecond = name == "first_types" ? boolBox : intBox;
        EXPECT_EQ(linked.GetTypeAt(firstTypeId), expectedFirst);
        EXPECT_EQ(linked.GetTypeAt(secondTypeId), expectedSecond);
        EXPECT_NE(firstTypeId, secondTypeId);
        EXPECT_EQ(linked.GetClassId(firstTypeId), linked.GetClassId(secondTypeId));
        EXPECT_EQ(linked.GetTypeAt(code.Get(offset + 8)), builder.GetInt64Ty());
        EXPECT_EQ(code.Get(offset + 10), secondTypeId);
        EXPECT_EQ(code.Get(offset + 6), offset + 11);
    }
    EXPECT_EQ(checked, 2);
}
