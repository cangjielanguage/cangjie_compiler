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

#ifdef CANGJIE_CODEGEN_CJNATIVE_BACKEND
TEST_F(CGModuleTest, LinuxAmd64SRetConsumesIntegerRegister)
{
    GlobalOptions options;
    options.target.arch = Triple::ArchType::X86_64;
    options.target.os = Triple::OSType::LINUX;
    CHIRData data;
    CHIR::CHIRBuilder builder(data.GetCHIRContext());
    CHIR::Package* package = builder.CreatePackage("test");
    data.AppendNewPackage(package);
    CGPkgContext pkgContext(data, options, false, {});
    SubCHIRPackage subPackage(1);
    CGModule module(subPackage, pkgContext);
    LinuxAmd64CJNativeCGCFFI cffi(module);

    auto* int64Ty = builder.GetInt64Ty();
    auto* float64Ty = builder.GetFloat64Ty();
    DebugLocation loc{"test.cj", 1, {1, 1}, {1, 1}, {0}};
    auto createCStruct = [&](const std::string& name, std::initializer_list<CHIR::Type*> fields) {
        auto* def =
            builder.CreateStruct(loc, name, "_CN4test" + std::to_string(name.size()) + name + "E", "test", false);
        auto* ty = builder.GetType<CHIR::StructType>(def, std::vector<CHIR::Type*>{}, CHIR::ModalInfo{});
        def->SetType(*ty);
        size_t i = 0;
        for (auto* fieldTy : fields) {
            CHIR::MemberVarInfo info;
            info.name = "f" + std::to_string(i++);
            info.type = fieldTy;
            def->AddInstanceVar(info);
        }
        def->SetCStruct(true);
        return ty;
    };
    auto* big24 = createCStruct("Big24", {int64Ty, int64Ty, int64Ty});
    auto* big16 = createCStruct("Big16", {int64Ty, int64Ty});
    auto* mixed16 = createCStruct("Mixed16", {int64Ty, float64Ty});
    std::vector<CHIR::Type*> params{int64Ty, int64Ty, int64Ty, int64Ty, big16, int64Ty};

    // The hidden sret pointer occupies %rdi, so only one integer register is left after four Int64 arguments and
    // Big16 must be passed on the stack (byval pointer) instead of being split into two registers.
    auto* sretFuncTy = builder.GetType<CHIR::FuncType>(params, big24, false, true);
    auto* sretLlvmTy = cffi.GetCFuncType(*sretFuncTy);
    ASSERT_NE(sretLlvmTy, nullptr);
    EXPECT_TRUE(sretLlvmTy->getReturnType()->isVoidTy());
    ASSERT_EQ(sretLlvmTy->getNumParams(), 7u);
    EXPECT_TRUE(sretLlvmTy->getParamType(0)->isPointerTy());
    EXPECT_TRUE(sretLlvmTy->getParamType(5)->isPointerTy());
    EXPECT_TRUE(sretLlvmTy->getParamType(6)->isIntegerTy(64));

    auto* sretFn =
        llvm::Function::Create(sretLlvmTy, llvm::Function::ExternalLinkage, "c_sret_big16", module.GetLLVMModule());
    ASSERT_NE(sretFn, nullptr);
    cffi.AddFunctionAttr(*sretFuncTy, *sretFn);
    EXPECT_TRUE(sretFn->getArg(0)->hasStructRetAttr());
    EXPECT_TRUE(sretFn->getArg(5)->hasByValAttr());

    // Without sret all six integer registers are available, so Big16 is still split into two registers.
    auto* plainFuncTy = builder.GetType<CHIR::FuncType>(params, int64Ty, false, true);
    auto* plainLlvmTy = cffi.GetCFuncType(*plainFuncTy);
    ASSERT_NE(plainLlvmTy, nullptr);
    EXPECT_TRUE(plainLlvmTy->getReturnType()->isIntegerTy(64));
    ASSERT_EQ(plainLlvmTy->getNumParams(), 7u);
    EXPECT_TRUE(plainLlvmTy->getParamType(4)->isIntegerTy(64));
    EXPECT_TRUE(plainLlvmTy->getParamType(5)->isIntegerTy(64));
    EXPECT_TRUE(plainLlvmTy->getParamType(6)->isIntegerTy(64));

    // A mixed {Int64, Float64} struct after five Int64 arguments needs the 6th integer register.
    // With sret all six integer registers are already used, so Mixed16 must be passed byval; without sret
    // it is still split into (i64, double).
    std::vector<CHIR::Type*> mixedParams{int64Ty, int64Ty, int64Ty, int64Ty, int64Ty, mixed16};
    auto* mixedSretFuncTy = builder.GetType<CHIR::FuncType>(mixedParams, big24, false, true);
    auto* mixedSretLlvmTy = cffi.GetCFuncType(*mixedSretFuncTy);
    ASSERT_NE(mixedSretLlvmTy, nullptr);
    EXPECT_TRUE(mixedSretLlvmTy->getReturnType()->isVoidTy());
    ASSERT_EQ(mixedSretLlvmTy->getNumParams(), 7u);
    EXPECT_TRUE(mixedSretLlvmTy->getParamType(0)->isPointerTy());
    EXPECT_TRUE(mixedSretLlvmTy->getParamType(6)->isPointerTy());

    auto* mixedPlainFuncTy = builder.GetType<CHIR::FuncType>(mixedParams, int64Ty, false, true);
    auto* mixedPlainLlvmTy = cffi.GetCFuncType(*mixedPlainFuncTy);
    ASSERT_NE(mixedPlainLlvmTy, nullptr);
    EXPECT_TRUE(mixedPlainLlvmTy->getReturnType()->isIntegerTy(64));
    ASSERT_EQ(mixedPlainLlvmTy->getNumParams(), 7u);
    EXPECT_TRUE(mixedPlainLlvmTy->getParamType(5)->isIntegerTy(64));
    EXPECT_TRUE(mixedPlainLlvmTy->getParamType(6)->isDoubleTy());
}

TEST_F(CGModuleTest, LinuxAmd64FloatVectorSseRegisterAccounting)
{
    GlobalOptions options;
    options.target.arch = Triple::ArchType::X86_64;
    options.target.os = Triple::OSType::LINUX;
    CHIRData data;
    CHIR::CHIRBuilder builder(data.GetCHIRContext());
    CHIR::Package* package = builder.CreatePackage("test");
    data.AppendNewPackage(package);
    CGPkgContext pkgContext(data, options, false, {});
    SubCHIRPackage subPackage(1);
    CGModule module(subPackage, pkgContext);
    LinuxAmd64CJNativeCGCFFI cffi(module);

    auto* int64Ty = builder.GetInt64Ty();
    auto* float32Ty = builder.GetFloat32Ty();
    auto* float64Ty = builder.GetFloat64Ty();
    DebugLocation loc{"test.cj", 1, {1, 1}, {1, 1}, {0}};
    auto createCStruct = [&](const std::string& name, std::initializer_list<CHIR::Type*> fields) {
        auto* def =
            builder.CreateStruct(loc, name, "_CN4test" + std::to_string(name.size()) + name + "E", "test", false);
        auto* ty = builder.GetType<CHIR::StructType>(def, std::vector<CHIR::Type*>{}, CHIR::ModalInfo{});
        def->SetType(*ty);
        size_t i = 0;
        for (auto* fieldTy : fields) {
            CHIR::MemberVarInfo info;
            info.name = "f" + std::to_string(i++);
            info.type = fieldTy;
            def->AddInstanceVar(info);
        }
        def->SetCStruct(true);
        return ty;
    };

    auto* s2 = createCStruct("S2", {float32Ty, float32Ty});
    auto* s3 = createCStruct("S3", {float32Ty, float32Ty, float32Ty});
    auto* s4 = createCStruct("S4", {float32Ty, float32Ty, float64Ty});
    auto* s4Rev = createCStruct("S4Rev", {float64Ty, float32Ty, float32Ty});
    auto* s4F = createCStruct("S4F", {float32Ty, float32Ty, float32Ty, float32Ty});
    auto* s2I = createCStruct("S2I", {float32Ty, float32Ty, int64Ty});
    auto* sI2 = createCStruct("SI2", {int64Ty, float32Ty, float32Ty});

    auto* v2f32Ty = llvm::VectorType::get(llvm::Type::getFloatTy(module.GetLLVMContext()), 2, false);
    auto makeFunc = [&](const std::string& name, const std::vector<CHIR::Type*>& params) {
        auto* chirFuncTy = builder.GetType<CHIR::FuncType>(params, int64Ty, false, true);
        auto* llvmFuncTy = cffi.GetCFuncType(*chirFuncTy);
        EXPECT_NE(llvmFuncTy, nullptr);
        auto* fn = llvm::Function::Create(llvmFuncTy, llvm::Function::ExternalLinkage, name, module.GetLLVMModule());
        EXPECT_NE(fn, nullptr);
        cffi.AddFunctionAttr(*chirFuncTy, *fn);
        return fn;
    };

    // 1. 8 S2 arguments exhaust all 8 SSE registers, so the following S4 must be passed byval.
    {
        auto* fn = makeFunc("test_s2_s4", {s2, s2, s2, s2, s2, s2, s2, s2, s4});
        ASSERT_EQ(fn->arg_size(), 9u);
        for (unsigned i = 0; i < 8; ++i) {
            EXPECT_EQ(fn->getArg(i)->getType(), v2f32Ty);
            EXPECT_FALSE(fn->getArg(i)->hasByValAttr());
        }
        EXPECT_TRUE(fn->getArg(8)->getType()->isPointerTy());
        EXPECT_TRUE(fn->getArg(8)->hasByValAttr());
    }

    // 2. S3 expands to (<2 x float>, float) and must only consume SSE registers, never integer registers.
    {
        auto* fn = makeFunc("test_s3", {int64Ty, int64Ty, int64Ty, int64Ty, int64Ty, s3, s3});
        ASSERT_EQ(fn->arg_size(), 9u);
        for (unsigned i = 0; i < 5; ++i) {
            EXPECT_TRUE(fn->getArg(i)->getType()->isIntegerTy(64));
        }
        EXPECT_EQ(fn->getArg(5)->getType(), v2f32Ty);
        EXPECT_TRUE(fn->getArg(6)->getType()->isFloatTy());
        EXPECT_EQ(fn->getArg(7)->getType(), v2f32Ty);
        EXPECT_TRUE(fn->getArg(8)->getType()->isFloatTy());
        for (unsigned i = 0; i < fn->arg_size(); ++i) {
            EXPECT_FALSE(fn->getArg(i)->hasByValAttr());
        }
    }

    // 3. Spilled S2 arguments must be passed byval rather than <2 x float> on the stack.
    {
        auto* fn = makeFunc("test_s2_10", {s2, s2, s2, s2, s2, s2, s2, s2, s2, s2});
        ASSERT_EQ(fn->arg_size(), 10u);
        for (unsigned i = 0; i < 8; ++i) {
            EXPECT_EQ(fn->getArg(i)->getType(), v2f32Ty);
            EXPECT_FALSE(fn->getArg(i)->hasByValAttr());
        }
        for (unsigned i = 8; i < 10; ++i) {
            EXPECT_TRUE(fn->getArg(i)->getType()->isPointerTy());
            EXPECT_TRUE(fn->getArg(i)->hasByValAttr());
        }
    }

    // 4. With 1 SSE register left, S4 reverts to byval and leaves xmm7 free for the following S2.
    {
        auto* fn = makeFunc(
            "test_7f_s4_s2", {float32Ty, float32Ty, float32Ty, float32Ty, float32Ty, float32Ty, float32Ty, s4, s2});
        ASSERT_EQ(fn->arg_size(), 9u);
        for (unsigned i = 0; i < 7; ++i) {
            EXPECT_TRUE(fn->getArg(i)->getType()->isFloatTy());
        }
        EXPECT_TRUE(fn->getArg(7)->getType()->isPointerTy());
        EXPECT_TRUE(fn->getArg(7)->hasByValAttr());
        EXPECT_EQ(fn->getArg(8)->getType(), v2f32Ty);
        EXPECT_FALSE(fn->getArg(8)->hasByValAttr());
    }

    // 5. All integer registers exhausted: S4Rev (double, <2 x float>) and S4F (<2 x float>, <2 x float>) still expand.
    {
        auto* fn = makeFunc("test_s4rev_s4f", {int64Ty, int64Ty, int64Ty, int64Ty, int64Ty, int64Ty, s4Rev, s4F});
        ASSERT_EQ(fn->arg_size(), 10u);
        for (unsigned i = 0; i < 6; ++i) {
            EXPECT_TRUE(fn->getArg(i)->getType()->isIntegerTy(64));
        }
        EXPECT_TRUE(fn->getArg(6)->getType()->isDoubleTy());
        EXPECT_EQ(fn->getArg(7)->getType(), v2f32Ty);
        EXPECT_EQ(fn->getArg(8)->getType(), v2f32Ty);
        EXPECT_EQ(fn->getArg(9)->getType(), v2f32Ty);
        for (unsigned i = 0; i < fn->arg_size(); ++i) {
            EXPECT_FALSE(fn->getArg(i)->hasByValAttr());
        }
    }

    // 6. Mixed <2 x float> + Int64 structs consume one integer register and one SSE register each.
    {
        auto* fn = makeFunc("test_mixed_s2i_si2", {int64Ty, int64Ty, int64Ty, int64Ty, int64Ty, s2I, sI2});
        ASSERT_EQ(fn->arg_size(), 8u);
        for (unsigned i = 0; i < 5; ++i) {
            EXPECT_TRUE(fn->getArg(i)->getType()->isIntegerTy(64));
        }
        EXPECT_EQ(fn->getArg(5)->getType(), v2f32Ty);
        EXPECT_FALSE(fn->getArg(5)->hasByValAttr());
        EXPECT_TRUE(fn->getArg(6)->getType()->isIntegerTy(64));
        EXPECT_FALSE(fn->getArg(6)->hasByValAttr());
        EXPECT_TRUE(fn->getArg(7)->getType()->isPointerTy());
        EXPECT_TRUE(fn->getArg(7)->hasByValAttr());
    }
}
#endif
