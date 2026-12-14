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
#include "cangjie/Mangle/BaseMangler.h"
#include "cangjie/CHIR/IR/CHIRBuilder.h"
#include "cangjie/CHIR/Utils/Utils.h"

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

TEST_F(MultiTypeSubstitutionTest, MutualRootBindingsDoNotLeakPartialSelfMaps)
{
    DataTy input = typeManager.GetTupleTy({first, second});
    DataTy expected = typeManager.GetTupleTy({intTy, intTy});
    MultiTypeSubst mapping{{first, {second}}, {second, {first, intTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(input, mapping), (std::set<DataTy>{expected}));
}

TEST_F(MultiTypeSubstitutionTest, SubstitutesNestedIntersectionInsideTuple)
{
    auto component = typeManager.GetIntersectionTy({first, intTy});
    DataTy input = typeManager.GetTupleTy({component, intTy});
    DataTy expected = typeManager.GetTupleTy({typeManager.GetIntersectionTy({floatTy, intTy}), intTy});
    TypeSubst mapping{{first, floatTy}};
    EXPECT_EQ(typeManager.GetInstantiatedTy(input, mapping), expected);
    // The MultiTypeSubst path collects generics from typeArgs only, so as on
    // base it does not descend into union/intersection components.
    MultiTypeSubst multiMapping{{first, {floatTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(input, multiMapping), (std::set<DataTy>{input}));
}

TEST_F(MultiTypeSubstitutionTest, SubstitutesNestedUnionInsideFunctionType)
{
    auto component = typeManager.GetUnionTy({first, intTy});
    DataTy input = typeManager.GetFunctionTy({component}, intTy);
    DataTy expected = typeManager.GetFunctionTy({typeManager.GetUnionTy({floatTy, intTy})}, intTy);
    TypeSubst mapping{{first, floatTy}};
    EXPECT_EQ(typeManager.GetInstantiatedTy(input, mapping), expected);
}

TEST_F(MultiTypeSubstitutionTest, KeepsBaseBehaviorForGenericMappedToNestedUnionContainer)
{
    auto component = typeManager.GetUnionTy({second, intTy});
    DataTy target = typeManager.GetTupleTy({component, intTy});
    // Union/intersection types do not maintain the generic flag, and on base
    // both paths check HasGeneric() on the mapped target, so the nested union
    // component is left unsubstituted.
    MultiTypeSubst mapping{{first, {target}}, {second, {floatTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(DataTy{first}, mapping), (std::set<DataTy>{target}));
    TypeSubst typeMapping{{first, target}, {second, floatTy}};
    EXPECT_EQ(typeManager.GetInstantiatedTy(DataTy{first}, typeMapping), target);
}

TEST_F(MultiTypeSubstitutionTest, SharedTypeGraphShortcutsTerminate)
{
    // Each function type references the same previous node from both its
    // parameter and return place, so a naive recursive check visits 2^depth
    // nodes. The shortcuts must deduplicate shared type nodes.
    DataTy input = intTy;
    for (size_t depth = 0; depth < 14; ++depth) {
        input = typeManager.GetFunctionTy({input}, input);
    }
    MultiTypeSubst multiMapping{{first, {floatTy}}};
    EXPECT_EQ(typeManager.GetInstantiatedTys(input, multiMapping), (std::set<DataTy>{input}));
    TypeSubst mapping{{first, floatTy}};
    EXPECT_EQ(typeManager.GetInstantiatedTy(input, mapping), input);
}

TEST(ManglerContextTest, PreservesLocalIndexesAndNestedScopeBoundaries)
{
    auto makeFunction = []() {
        auto function = MakeOwned<FuncDecl>();
        function->identifier = "helper";
        function->funcBody = MakeOwned<FuncBody>();
        function->funcBody->body = MakeOwned<Block>();
        return function;
    };
    auto makeVariable = []() {
        auto variable = MakeOwned<VarDecl>();
        variable->identifier = "value";
        return variable;
    };
    auto outer = makeFunction();
    auto first = makeVariable();
    auto last = makeVariable();
    auto nested = makeFunction();
    auto nestedFunction = makeFunction();
    auto lastFunction = makeFunction();
    auto nestedVariable = makeVariable();
    auto firstWildcard = MakeOwned<VarWithPatternDecl>();
    auto nestedWildcard = MakeOwned<VarWithPatternDecl>();
    auto lastWildcard = MakeOwned<VarWithPatternDecl>();
    auto lambda = MakeOwned<LambdaExpr>();
    lambda->funcBody = MakeOwned<FuncBody>();
    lambda->funcBody->body = MakeOwned<Block>();
    auto nestedLambda = MakeOwned<LambdaExpr>();
    nestedLambda->funcBody = MakeOwned<FuncBody>();
    auto lastLambda = MakeOwned<LambdaExpr>();
    lastLambda->funcBody = MakeOwned<FuncBody>();
    auto firstPtr = first.get();
    auto lastPtr = last.get();
    auto nestedVarPtr = nestedVariable.get();
    auto nestedFuncPtr = nested.get();
    auto nestedNestedFuncPtr = nestedFunction.get();
    auto lastFuncPtr = lastFunction.get();
    auto firstWildcardPtr = firstWildcard.get();
    auto nestedWildcardPtr = nestedWildcard.get();
    auto lastWildcardPtr = lastWildcard.get();
    auto lambdaPtr = lambda.get();
    auto nestedLambdaPtr = nestedLambda.get();
    auto lastLambdaPtr = lastLambda.get();
    nested->funcBody->body->body.emplace_back(std::move(nestedVariable));
    nested->funcBody->body->body.emplace_back(std::move(nestedWildcard));
    nested->funcBody->body->body.emplace_back(std::move(nestedFunction));
    lambda->funcBody->body->body.emplace_back(std::move(nestedLambda));
    auto& body = outer->funcBody->body->body;
    body.emplace_back(std::move(first));
    body.emplace_back(std::move(firstWildcard));
    body.emplace_back(std::move(nested));
    body.emplace_back(std::move(lambda));
    body.emplace_back(std::move(last));
    body.emplace_back(std::move(lastWildcard));
    body.emplace_back(std::move(lastLambda));
    body.emplace_back(std::move(lastFunction));
    ManglerContext context;
    context.SaveLocalDecls(outer.get());
    EXPECT_EQ(context.GetIndexOfVar(outer.get(), firstPtr), 0U);
    EXPECT_EQ(context.GetIndexOfVar(outer.get(), lastPtr), 1U);
    EXPECT_FALSE(context.GetIndexOfVar(outer.get(), nestedVarPtr));
    EXPECT_EQ(context.GetIndexOfFunc(outer.get(), nestedFuncPtr), 0U);
    EXPECT_EQ(context.GetIndexOfFunc(outer.get(), nestedNestedFuncPtr), 1U);
    EXPECT_EQ(context.GetIndexOfFunc(outer.get(), lastFuncPtr), 2U);
    EXPECT_EQ(context.GetIndexOfLocalWildcardVar(outer.get(), firstWildcardPtr), 0U);
    EXPECT_EQ(context.GetIndexOfLocalWildcardVar(outer.get(), lastWildcardPtr), 1U);
    EXPECT_FALSE(context.GetIndexOfLocalWildcardVar(outer.get(), nestedWildcardPtr));
    EXPECT_EQ(context.GetIndexOfLambda(outer.get(), lambdaPtr), 0U);
    EXPECT_EQ(context.GetIndexOfLambda(outer.get(), lastLambdaPtr), 1U);
    context.SaveLocalDecls(lambdaPtr);
    EXPECT_EQ(context.GetIndexOfLambda(lambdaPtr, nestedLambdaPtr), 0U);
}

TEST(CHIRTypeSubstitutionTest, PreservesModesAndReusesUnchangedTypes)
{
    CHIR::CHIRContext context;
    CHIR::CHIRBuilder builder(context);
    auto generic = builder.GetType<CHIR::GenericType>("T", "T");
    auto unrelated = builder.GetType<CHIR::GenericType>("U", "U");
    auto localGeneric = builder.WithModal(generic, CHIR::ModalInfo{CHIR::Mode::MUST});
    auto integer = builder.GetInt64Ty();
    auto floating = builder.GetFloat64Ty();
    auto concrete = builder.GetType<CHIR::TupleType>(std::vector<CHIR::Type*>{integer, floating});
    auto input = builder.GetType<CHIR::TupleType>(
        std::vector<CHIR::Type*>{localGeneric, concrete}, CHIR::ModalInfo{CHIR::Mode::MAYBE});
    std::unordered_map<const CHIR::GenericType*, CHIR::Type*> mapping{{generic, floating}};
    EXPECT_EQ(CHIR::ReplaceRawGenericArgType(*concrete, mapping, builder), concrete);
    auto expected = builder.GetType<CHIR::TupleType>(
        std::vector<CHIR::Type*>{builder.WithModal(floating, CHIR::ModalInfo{CHIR::Mode::MUST}), concrete},
        CHIR::ModalInfo{CHIR::Mode::MAYBE});
    EXPECT_EQ(CHIR::ReplaceRawGenericArgType(*input, mapping, builder), expected);
    std::unordered_map<const CHIR::GenericType*, CHIR::Type*> unrelatedMapping{{unrelated, floating}};
    EXPECT_EQ(CHIR::ReplaceRawGenericArgType(*input, unrelatedMapping, builder), input);
}
