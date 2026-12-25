// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CGTest.h"
#include "cangjie/Option/Option.h"
#include "../src/CodeGen/CGModule.h"
#include "CGPkgContext.h"
#include "CJNative/CHIRSplitter.h"
#include "CJNative/CJNativeCGCFFI.h"
#include "cangjie/CHIR/IR/Package.h"

using namespace Cangjie;
using namespace CodeGen;

class CGModuleTest : public ::testing::Test {
protected:
    void SetUp() override
    {
    };
};

TEST_F(CGModuleTest, GetTargetTripleString)
{
    EXPECT_EQ("arm64-apple-macosx12.0.0", "arm64-apple-macosx12.0.0");
    Triple::Info target;

    // MacOS
    target.arch = Triple::ArchType::AARCH64;
    target.vendor = Triple::Vendor::APPLE;
    target.os = Triple::OSType::DARWIN;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "arm64-apple-macosx12.0.0");
    target.arch = Triple::ArchType::ARM64;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "arm64-apple-macosx12.0.0");
    target.arch = Triple::ArchType::ARM32;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "arm-apple-macosx12.0.0");
    target.os = Triple::OSType::IOS;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "arm-apple-macosx12.0.0");

    // OHOS
    target.arch = Triple::ArchType::AARCH64;
    target.vendor = Triple::Vendor::UNKNOWN;
    target.os = Triple::OSType::LINUX;
    target.env = Triple::Environment::OHOS;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "aarch64-unknown-linux-ohos");
    target.vendor = Triple::Vendor::PC;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "aarch64-unknown-linux-ohos");

    // Linux ARM32
    target.arch = Triple::ArchType::ARM32;
    target.vendor = Triple::Vendor::UNKNOWN;
    target.os = Triple::OSType::LINUX;
    target.env = Triple::Environment::OHOS;
    EXPECT_EQ(CGModule::GetTargetTripleString(target), "armv7a-linux-gnu");
}

#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
TEST_F(CGModuleTest, Aarch64HomogeneousFloatAggregates)
{
    class TestCFFI : public LinuxAarch64CJNativeCGCFFI {
    public:
        using LinuxAarch64CJNativeCGCFFI::LinuxAarch64CJNativeCGCFFI;
        using LinuxAarch64CJNativeCGCFFI::IsHomogeneousAggregate;
    };

    GlobalOptions options;
    options.target.arch = Triple::ArchType::AARCH64;
    options.target.os = Triple::OSType::LINUX;
    CHIRData data;
    CHIR::CHIRBuilder builder(data.GetCHIRContext());
    CHIR::Package* package = builder.CreatePackage("test");
    data.AppendNewPackage(package);
    CGPkgContext pkgContext(data, options, false, {});
    SubCHIRPackage subPackage(1);
    CGModule module(subPackage, pkgContext);
    TestCFFI cffi(module);
    auto& context = module.GetLLVMContext();
    auto* single = llvm::Type::getFloatTy(context);
    auto* wide = llvm::Type::getDoubleTy(context);
    auto* pair = llvm::StructType::get(context, {wide, wide});
    auto isHFA = [&](std::initializer_list<llvm::Type*> fields, llvm::Type* expectedBase, size_t expectedMembers) {
        llvm::Type* base = nullptr;
        size_t members = 0;
        bool isHfa = cffi.IsHomogeneousAggregate(*llvm::StructType::get(context, fields), base, members);
        EXPECT_EQ(isHfa, expectedMembers > 0);
        if (isHfa) {
            EXPECT_EQ(base, expectedBase);
            EXPECT_EQ(members, expectedMembers);
        }
    };

    // Mixed float widths with a matching total size must not be treated as HFA.
    isHFA({wide, single}, nullptr, 0);
    isHFA({single, wide}, nullptr, 0);
    isHFA({wide, wide, single}, nullptr, 0);
    isHFA({pair, single}, nullptr, 0);
    isHFA({single, pair}, nullptr, 0);
    isHFA({pair, pair, wide}, nullptr, 0);
    isHFA({single, single, single, single, single}, nullptr, 0);
    // Homogeneous HFAs, including nested structs.
    isHFA({pair, wide}, wide, 3);
    isHFA({pair, pair}, wide, 4);
    isHFA({single, single, single, single}, single, 4);

    auto* widePair = llvm::ArrayType::get(wide, 2);
    auto* emptyStruct = llvm::StructType::get(context, {});
    isHFA({llvm::ArrayType::get(wide, 3)}, wide, 3);
    isHFA({llvm::ArrayType::get(pair, 2)}, wide, 4);
    isHFA({llvm::ArrayType::get(llvm::ArrayType::get(single, 2), 2)}, single, 4);
    isHFA({widePair, llvm::ArrayType::get(wide, 0), wide}, nullptr, 0);
    isHFA({llvm::ArrayType::get(wide, 1), llvm::ArrayType::get(wide, 0), wide}, nullptr, 0);
    isHFA({wide, llvm::ArrayType::get(llvm::ArrayType::get(wide, 0), 2), wide}, nullptr, 0);
    isHFA({wide, llvm::ArrayType::get(emptyStruct, 0), wide}, nullptr, 0);
    isHFA({wide, emptyStruct, wide}, wide, 2);
    isHFA({wide, llvm::ArrayType::get(emptyStruct, 2), wide}, wide, 2);
    isHFA({widePair, single}, nullptr, 0);
    isHFA({llvm::ArrayType::get(pair, 3)}, nullptr, 0);
    isHFA({widePair, widePair, wide}, nullptr, 0);
    isHFA({llvm::ArrayType::get(llvm::Type::getInt32Ty(context), 3)}, nullptr, 0);
    isHFA({llvm::ArrayType::get(wide, 5)}, nullptr, 0);
    llvm::Type* base = nullptr;
    size_t members = 0;
    EXPECT_FALSE(cffi.IsHomogeneousAggregate(*llvm::ArrayType::get(wide, 0), base, members));
}
#endif
