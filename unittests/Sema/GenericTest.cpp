// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * Generic instantiation related unit tests.
 */

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"

#define private public
#include "TestCompilerInstance.h"
#include "cangjie/AST/Match.h"

using namespace Cangjie;
using namespace AST;

class GenericTest : public testing::Test {
protected:
    void SetUp() override
    {
#ifdef _WIN32
        std::string command;
        int err = 0;
        if (FileUtil::FileExist("testTempFiles")) {
            std::string command = "rmdir /s /q testTempFiles";
            int err = system(command.c_str());
            std::cout << err;
        }
        command = "mkdir testTempFiles";
        err = system(command.c_str());
        ASSERT_EQ(0, err);

        srcPath = projectPath + "\\tests\\LLT\\Sema\\generics\\";
        packagePath = packagePath + "\\";
#else
        std::string command;
        int err = 0;
        if (FileUtil::FileExist("testTempFiles")) {
            command = "rm -rf testTempFiles";
            err = system(command.c_str());
            ASSERT_EQ(0, err);
        }
        command = "mkdir -p testTempFiles";
        err = system(command.c_str());
        ASSERT_EQ(0, err);
        srcPath = projectPath + "/tests/LLT/Sema/generics/";
        packagePath = packagePath + "/";
#endif
#ifdef __x86_64__
        invocation.globalOptions.target.arch = Cangjie::Triple::ArchType::X86_64;
#else
        invocation.globalOptions.target.arch = Cangjie::Triple::ArchType::AARCH64;
#endif
#ifdef _WIN32
        invocation.globalOptions.target.os = Cangjie::Triple::OSType::WINDOWS;
#elif defined(__unix__)
        invocation.globalOptions.target.os = Cangjie::Triple::OSType::LINUX;
#endif
    }

#ifdef PROJECT_SOURCE_DIR
    // Gets the absolute path of the project from the compile parameter.
    std::string projectPath = PROJECT_SOURCE_DIR;
#else
    // Just in case, give it a default value.
    // Assume the initial is in the build directory.
    std::string projectPath = "..";
#endif
    std::string packagePath = "testTempFiles";
    std::string srcPath;
    DiagnosticEngine diag;
    CompilerInvocation invocation;
    std::unique_ptr<TestCompilerInstance> instance;
};

class MultiTypeSubstitutionTest : public testing::Test {
protected:
    GenericParamDecl firstDecl;
    GenericParamDecl secondDecl;
    GenericParamDecl thirdDecl;
    TypeManager typeManager;
    Ptr<GenericsTy> first;
    Ptr<GenericsTy> second;
    Ptr<GenericsTy> third;
    DataTy intTy = TypeManager::GetPrimitiveTy(TypeKind::TYPE_INT64);
    DataTy floatTy = TypeManager::GetPrimitiveTy(TypeKind::TYPE_FLOAT64);

    void SetUp() override
    {
        firstDecl.identifier = "First";
        secondDecl.identifier = "Second";
        thirdDecl.identifier = "Third";
        first = typeManager.GetGenericsTy(firstDecl);
        second = typeManager.GetGenericsTy(secondDecl);
        third = typeManager.GetGenericsTy(thirdDecl);
    }
};

TEST_F(MultiTypeSubstitutionTest, ConcreteTypeIgnoresUnrelatedBindings)
{
    DataTy tuple = typeManager.GetTupleTy({intTy, floatTy});
    MultiTypeSubst mapping{{first, {second}}, {second, {intTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(tuple, mapping), (std::set<DataTy>{tuple}));
}

TEST_F(MultiTypeSubstitutionTest, FollowsTransitiveAndAlternativeBindings)
{
    MultiTypeSubst mapping{{first, {second, third}}, {second, {intTy}}, {third, {floatTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(DataTy{first}, mapping), (std::set<DataTy>{intTy, floatTy}));
}

TEST_F(MultiTypeSubstitutionTest, CyclicBindingsTerminate)
{
    MultiTypeSubst mapping{{first, {second}}, {second, {first}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(DataTy{first}, mapping), (std::set<DataTy>{first}));
}

TEST_F(MultiTypeSubstitutionTest, IgnoresSelfWhenAnAlternativeExists)
{
    MultiTypeSubst mapping{{first, {first, intTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(DataTy{first}, mapping), (std::set<DataTy>{intTy}));
}

TEST_F(MultiTypeSubstitutionTest, SubstitutesRepeatedNestedParameters)
{
    DataTy nested = typeManager.GetTupleTy({second, second});
    DataTy expected = typeManager.GetTupleTy({intTy, intTy});
    MultiTypeSubst mapping{{first, {nested}}, {second, {intTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(DataTy{first}, mapping), (std::set<DataTy>{expected}));
}

TEST_F(MultiTypeSubstitutionTest, RemovesSelfReferencesPerBinding)
{
    DataTy sharedTarget = typeManager.GetTupleTy({second, second});
    MultiTypeSubst mapping{{first, {sharedTarget}}, {second, {sharedTarget}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(DataTy{first}, mapping), (std::set<DataTy>{sharedTarget}));
}

TEST_F(MultiTypeSubstitutionTest, PreservesDependenciesBetweenRootParameters)
{
    DataTy input = typeManager.GetTupleTy({first, second});
    DataTy nested = typeManager.GetTupleTy({second, second});
    DataTy substituted = typeManager.GetTupleTy({intTy, intTy});
    DataTy expected = typeManager.GetTupleTy({substituted, intTy});
    MultiTypeSubst mapping{{first, {nested}}, {second, {intTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(input, mapping), (std::set<DataTy>{expected}));
}

TEST_F(MultiTypeSubstitutionTest, EnumeratesAlternativesConsistentlyWithinAType)
{
    DataTy input = typeManager.GetTupleTy({first, first});
    DataTy integers = typeManager.GetTupleTy({intTy, intTy});
    DataTy floats = typeManager.GetTupleTy({floatTy, floatTy});
    MultiTypeSubst mapping{{first, {intTy, floatTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(input, mapping), (std::set<DataTy>{integers, floats}));
}

TEST_F(MultiTypeSubstitutionTest, RetainsFunctionCastNormalizationForConcreteTypes)
{
    DataTy inferenceFunction = typeManager.GetFunctionTy({intTy}, floatTy, {false, false, false, true});
    DataTy ordinaryFunction = typeManager.GetFunctionTy({intTy}, floatTy);
    DataTy input = typeManager.GetTupleTy({inferenceFunction, intTy});
    DataTy expected = typeManager.GetTupleTy({ordinaryFunction, intTy});
    TypeSubst mapping{{first, floatTy}};
    EXPECT_EQ(typeManager.GetInstantiatedTy(input, mapping), expected);
    EXPECT_EQ(typeManager.GetInstantiatedTy(expected, mapping), expected);
}

TEST_F(MultiTypeSubstitutionTest, SubstitutesIntersectionAndUnionComponents)
{
    TypeSubst mapping{{first, floatTy}};
    auto intersection = typeManager.GetIntersectionTy({first, intTy});
    auto unionTy = typeManager.GetUnionTy({first, intTy});
    // These internal types do not maintain the HasGeneric() flag.
    EXPECT_EQ(typeManager.GetInstantiatedTy(intersection, mapping),
        typeManager.GetIntersectionTy({floatTy, intTy}));
    EXPECT_EQ(typeManager.GetInstantiatedTy(unionTy, mapping),
        typeManager.GetUnionTy({floatTy, intTy}));
}
