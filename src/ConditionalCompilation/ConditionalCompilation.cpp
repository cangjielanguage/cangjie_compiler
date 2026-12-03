// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements macro conditional compilation related apis for compiler.
 */

#include <algorithm>
#include <regex>
#include <type_traits>

#include "ConditionalCompilationImpl.h"
#include "cangjie/AST/Match.h"
#include "cangjie/AST/Walker.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Basic/Utils.h"
#include "cangjie/Basic/Version.h"
#include "cangjie/Frontend/CompilerInstance.h"
#include "cangjie/Option/Option.h"
#include "cangjie/Utils/FileUtil.h"
#include "cangjie/Utils/Utils.h"
#include "cangjie/ConditionalCompilation/ConditionalCompilation.h"

using namespace Cangjie::FileUtil;
using namespace Cangjie::Triple;

using namespace Cangjie;
using namespace Cangjie::AST;

namespace {
const std::string BACKEND_STR = "backend";
const std::string ARCH_STR = "arch";
const std::string OS_STR = "os";
const std::string CJC_VERSION_STR = "cjc_version";
const std::string DEBUG_STR = "debug";
const std::string TEST_STR = "test";
const std::string ENV_STR = "env";
const std::string CONDITION_TRUE = "1"; // Used in debug and test condition variable.
// Condition value map.
const std::unordered_set<std::string> TARGET_CONDITION = {
    BACKEND_STR,
    ARCH_STR,
    OS_STR,
    CJC_VERSION_STR,
    DEBUG_STR,
    TEST_STR,
    ENV_STR,
};
// Condition supported op map.
const std::unordered_map<std::string, std::vector<TokenKind>> CONDITION_OP = {
    {
        BACKEND_STR,
        {
            TokenKind::EQUAL,
            TokenKind::NOTEQ,
        },
    },
    {
        ARCH_STR,
        {
            TokenKind::EQUAL,
            TokenKind::NOTEQ,
        },
    },
    {
        OS_STR,
        {
            TokenKind::EQUAL,
            TokenKind::NOTEQ,
        },
    },
    {
        CJC_VERSION_STR,
        {
            TokenKind::EQUAL,
            TokenKind::NOTEQ,
            TokenKind::GT,
            TokenKind::LT,
            TokenKind::GE,
            TokenKind::LE,
        },
    },
    {
        DEBUG_STR,
        {},
    },
    {
        TEST_STR,
        {},
    },
    {
        ENV_STR,
        {
            TokenKind::EQUAL,
            TokenKind::NOTEQ,
        }
    }
};
// Condition supported values map.
const std::map<std::string, std::vector<std::string>> CONDITION_VALUES = {
    {
        BACKEND_STR,
        {
            "cjnative",
        },
    },
    {
        ARCH_STR,
        {
            "x86_64",
            "aarch64",
            "arm",
        },
    },
    {
        OS_STR, // consistent with the official style.
        {
            "Windows",
            "Linux",
            "macOS",
            "iOS",
        },
    },
    {
        ENV_STR,
        {
            "",
            "gnu",
            "ohos",
            "simulator",
            "android",
        }
    },
};
} // namespace

/**
 * @brief Compare two version information.
 * @param left Left version to compare.
 * @param right Right version to compare.
 * @return -1 if left < right, 0 if left == right, 1 if left > right.
 * Only compares major.minor.patch, ignoring any pre-release suffixes.
 */
int ConditionalCompilationImpl::CompareVersion(const VersionInfo& left, const VersionInfo& right)
{
    if (left.major != right.major) {
        return (left.major < right.major) ? -1 : 1;
    }
    if (left.minor != right.minor) {
        return (left.minor < right.minor) ? -1 : 1;
    }
    if (left.patch != right.patch) {
        return (left.patch < right.patch) ? -1 : 1;
    }

    return 0;
}

/**
 * @brief Evaluate version comparison expression.
 * @param expr Binary expression with comparison operator.
 * @param left Left version operand.
 * @param right Right version operand.
 * @return true if comparison result matches the operator.
 */
bool ConditionalCompilationImpl::EvalVersion(const BinaryExpr& expr,
    const VersionInfo& left, const VersionInfo& right) const
{
    int cmp = CompareVersion(left, right);
    switch (expr.op) {
        case TokenKind::EQUAL:
            return cmp == 0;
        case TokenKind::NOTEQ:
            return cmp != 0;
        case TokenKind::GT:
            return cmp > 0;
        case TokenKind::LT:
            return cmp < 0;
        case TokenKind::GE:
            return cmp >= 0;
        case TokenKind::LE:
            return cmp <= 0;
        default:
            return false;
    }
}

ConditionalCompilationImpl::ConditionalCompilationImpl(CompilerInstance* c)
    : ci(c),
      backendType(ci->invocation.globalOptions.backend),
      triple(ci->invocation.globalOptions.target),
      cjcVersionInfo(ParseVersion(CANGJIE_VERSION)),
      debug(ci->invocation.globalOptions.enableCompileDebug),
      test(ci->invocation.globalOptions.enableCompileTest),
      passedCondition(ci->invocation.globalOptions.passedWhenKeyValue)
{
    // in cjc cfg has been parsed, in lsp need parse and check cfg here.
    if (ci->invocation.globalOptions.enableMacroInLSP) {
        if (!passedCondition.empty()) {
            for (auto it : passedCondition) {
                if (TARGET_CONDITION.count(it.first) != 0) {
                    ci->diag.DiagnoseRefactor(DiagKindRefactor::dirver_cfg_same_with_builtin, DEFAULT_POSITION);
                }
            }
            if (!ci->invocation.globalOptions.passedWhenCfgPaths.empty()) {
                ci->diag.DiagnoseRefactor(DiagKindRefactor::driver_cfg_path_ignored, DEFAULT_POSITION);
            }
        } else {
            const std::string cfgFileName("cfg.toml");
            for (auto& path : ci->invocation.globalOptions.passedWhenCfgPaths) {
                std::string filePath = JoinPath(path, cfgFileName);
                if (!FileExist(filePath)) {
                    ci->diag.DiagnoseRefactor(
                        DiagKindRefactor::driver_warning_no_such_file, DEFAULT_POSITION, filePath);
                    continue;
                }
                (void)SetupConditionalCompilationCfgFromFile(filePath, passedCondition, ci->diag);
                return;
            }
            // parse cfg.toml in default path
            std::string defaultCfgFilePath = ci->invocation.globalOptions.packagePaths.empty()
                ? cfgFileName
                : JoinPath(ci->invocation.globalOptions.packagePaths[0], cfgFileName);
            if (!FileExist(defaultCfgFilePath)) {
                return;
            }
            (void)SetupConditionalCompilationCfgFromFile(defaultCfgFilePath, passedCondition, ci->diag);
        }
    }
}

static inline auto IsLogicBinaryExpr(const BinaryExpr& expr) -> bool
{
    return expr.op >= TokenKind::AND && expr.op <= TokenKind::OR;
}

static inline auto IsJudgeBinaryExpr(const BinaryExpr& expr) -> bool
{
    return expr.op >= TokenKind::NOTEQ && expr.op <= TokenKind::EQUAL;
}

static inline auto IsRangeBinaryExpr(const BinaryExpr& expr) -> bool
{
    return expr.op >= TokenKind::LT && expr.op <= TokenKind::GE;
}

std::string ConditionalCompilationImpl::GetOSType() const
{
    switch (triple.os) {
        case Triple::OSType::DARWIN:
            return "macOS";
        case Triple::OSType::IOS:
            return "iOS";
        case Triple::OSType::WINDOWS:
            return "Windows";
        case Triple::OSType::LINUX:
            return "Linux";
        case Triple::OSType::UNKNOWN:
        default:
            break;
    }
    return triple.OSToString();
}

/**
 * @brief Get current cjc version string.
 * @return Version string in format: x.y.z
 */
std::string ConditionalCompilationImpl::GetCJCVersion() const
{
    return std::to_string(cjcVersionInfo.major) + "." +
           std::to_string(cjcVersionInfo.minor) + "." +
           std::to_string(cjcVersionInfo.patch);
}

std::optional<std::string> ConditionalCompilationImpl::GetUserDefinedInfoByName(const std::string& name) const
{
    auto passedValues = GetPassedValues();
    if (passedValues.count(name) == 0) {
        return std::nullopt; // "" is one of env options. 
    }

    return passedValues.at(name);
}

bool ConditionalCompilationImpl::EvalLogicBinaryExpr(const BinaryExpr& be)
{
    if (be.op == TokenKind::AND) {
        return Utils::AllOf(EvalConditionExpr(be.leftExpr.operator*()), EvalConditionExpr(be.rightExpr.operator*()));
    } else {
        return Utils::AnyOf(EvalConditionExpr(be.leftExpr.operator*()), EvalConditionExpr(be.rightExpr.operator*()));
    }
}

bool ConditionalCompilationImpl::ConditionCheck(
    const std::string& conditionStr, const Position& begin, const std::string& right)
{ // If condition is not builtin and not user defined, break it.
    auto isBuiltin = TARGET_CONDITION.count(conditionStr) > 0;
    auto isUserDefined = !isBuiltin && passedCondition.count(conditionStr) == 1;
    if (!isBuiltin && !isUserDefined) {
        (void)ci->diag.DiagnoseRefactor(
            DiagKindRefactor::conditional_compilation_not_support_this_condition, begin, conditionStr);
        return false;
    }
    // Check `arch`, `env`, `backend` and `os` condition value.
    if (CONDITION_VALUES.count(conditionStr) > 0 && !Utils::In(right, CONDITION_VALUES.at(conditionStr))) {
        std::string supportedValues = "";
        for (const auto& it : CONDITION_VALUES.at(conditionStr)) {
            supportedValues += it + " ";
        }
        supportedValues.pop_back();
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_not_support_builtin_value, begin,
            conditionStr, right, supportedValues);
        return false;
    }
    // Check `cjc_version`.
    if (conditionStr == CJC_VERSION_STR) {
        std::regex cjcVersionRegex("[0-9]{1,2}[.][0-9]{1,2}[.][0-9]{1,2}");
        if (!std::regex_match(right, cjcVersionRegex)) {
            (void)ci->diag.DiagnoseRefactor(
                DiagKindRefactor::conditional_compilation_not_support_cjc_version_format, begin);
            return false;
        }
    }

    return true;
}

bool ConditionalCompilationImpl::Eval(const BinaryExpr& expr, const std::string& left, const std::string& right) const
{
    // Eval value.
    switch (expr.op) {
        case TokenKind::EQUAL: {
            return left == right;
        }
        case TokenKind::NOTEQ: {
            return left != right;
        }
        case TokenKind::GT:
            return left > right;
        case TokenKind::LT:
            return left < right;
        case TokenKind::GE:
            return left >= right;
        default:
            return left <= right;
    }
}

bool ConditionalCompilationImpl::EvalJudgeBinaryExpr(const BinaryExpr& be)
{
    if (be.leftExpr == nullptr || be.rightExpr == nullptr) {
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, be.begin);
        return false;
    }
    if (be.leftExpr->astKind != ASTKind::REF_EXPR) {
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, be.begin);
        return false;
    }
    if (be.rightExpr->astKind != ASTKind::LIT_CONST_EXPR) {
        (void)ci->diag.DiagnoseRefactor(
            DiagKindRefactor::conditional_compilation_invalid_condition_value, be.rightExpr->begin);
        return false;
    }
    auto right = RawStaticCast<LitConstExpr*>(be.rightExpr.get());
    if (right->kind != LitConstKind::STRING || right->siExpr) {
        (void)ci->diag.DiagnoseRefactor(
            DiagKindRefactor::conditional_compilation_invalid_condition_value, be.rightExpr->begin);
        return false;
    }
    auto left = RawStaticCast<RefExpr*>(be.leftExpr.get());
    auto conditionStr = left->ref.identifier;
    if (!ConditionCheck(conditionStr, be.begin, right->stringValue)) {
        return false;
    }
    auto relatedInfo = GetRelatedInfo(conditionStr);
    if (!relatedInfo.has_value()) {
        return false;
    }
    // Filter not support op.
    if (CONDITION_OP.count(conditionStr) > 0 && Utils::NotIn(be.op, CONDITION_OP.at(conditionStr))) {
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_not_support_op, be.begin,
            conditionStr.Val(), TOKENS[static_cast<int>(be.op)]);
        return false;
    }
    // Use version comparison for cjc_version
    if (conditionStr == CJC_VERSION_STR) {
        // The literal has been validated by ConditionCheck as exactly "major.minor.patch".
        VersionInfo rightVersion = ParseVersion(right->stringValue, true, false);
        if (!rightVersion.isValid) {
            (void)ci->diag.DiagnoseRefactor(
                DiagKindRefactor::conditional_compilation_not_support_cjc_version_format, be.begin);
            return false;
        }
        return EvalVersion(be, cjcVersionInfo, rightVersion);
    }
    auto leftValue = relatedInfo.value();
    return Eval(be, leftValue, right->stringValue);
}

bool ConditionalCompilationImpl::EvalBinaryExpr(const BinaryExpr& be)
{
    if (IsLogicBinaryExpr(be)) {
        return EvalLogicBinaryExpr(be);
    }
    if (IsJudgeBinaryExpr(be) || IsRangeBinaryExpr(be)) {
        return EvalJudgeBinaryExpr(be);
    }
    (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, be.begin);
    return false;
}

bool ConditionalCompilationImpl::EvalParenExpr(const ParenExpr& pe)
{
    if (pe.expr == nullptr) {
        return false;
    }
    return EvalConditionExpr(pe.expr.operator*());
}

bool ConditionalCompilationImpl::EvalUnaryExpr(const UnaryExpr& ue) const
{
    if (ue.expr == nullptr || ue.expr->astKind != ASTKind::REF_EXPR) {
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, ue.begin);
        return false;
    }
    auto conditionExpr = RawStaticCast<RefExpr*>(ue.expr.get());
    if (conditionExpr == nullptr || (conditionExpr->ref.identifier != DEBUG_STR &&
        conditionExpr->ref.identifier != TEST_STR)) {
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, ue.begin);
        return false;
    }
    if (ue.op != TokenKind::NOT) { // -debug or -test should compile error
        auto builder = ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, ue.begin);
        builder.AddNote("debug and test builtin conditions only support the logic ! operator");
        return false;
    }
    auto relatedInfo = GetRelatedInfo(conditionExpr->ref.identifier);
    if (!relatedInfo.has_value()) {
        return false;
    }
    return relatedInfo.value() != CONDITION_TRUE; // !debug or !test
}

bool ConditionalCompilationImpl::EvalRefExpr(const RefExpr& re) const
{
    if (re.ref.identifier != DEBUG_STR && re.ref.identifier != TEST_STR) {
        (void)ci->diag.DiagnoseRefactor(DiagKindRefactor::conditional_compilation_invalid_condition_expr, re.begin);
        return false;
    }
    auto relatedInfo = GetRelatedInfo(re.ref.identifier);
    if (!relatedInfo.has_value()) {
        return false;
    }
    return relatedInfo.value() == CONDITION_TRUE;
}

bool ConditionalCompilationImpl::EvalConditionExpr(const Expr& condition)
{
    switch (condition.astKind) {
        case ASTKind::BINARY_EXPR:
            return EvalBinaryExpr(static_cast<const BinaryExpr&>(condition));
        case ASTKind::UNARY_EXPR:
            return EvalUnaryExpr(static_cast<const UnaryExpr&>(condition));
        case ASTKind::REF_EXPR:
            return EvalRefExpr(static_cast<const RefExpr&>(condition));
        case ASTKind::PAREN_EXPR:
            return EvalParenExpr(static_cast<const ParenExpr&>(condition));
        default: {
            (void)ci->diag.DiagnoseRefactor(
                DiagKindRefactor::conditional_compilation_invalid_condition_expr, condition.begin);
            return false;
        }
    }
}

namespace {
// Whether the package belongs to the standard library ('std') or its extension modules
// ('stdx'). The module name is the first segment of the full package name.
bool IsStdOrStdxPackageModule(const std::string& fullPackageName)
{
    auto dotPos = fullPackageName.find('.');
    auto moduleName = dotPos == std::string::npos ? fullPackageName : fullPackageName.substr(0, dotPos);
    return moduleName == "std" || moduleName == "stdx";
}
} // namespace

void ConditionalCompilationImpl::HandleConditionalCompilation(const Package& root)
{
    // The EXPERIMENT_ONLY marker is only produced for the standard library and its extension
    // modules, and only when the compilation itself enables experimental features. The
    // condition name 'local_mode_api' is user-defined, so an unrelated package using the same
    // name must not have its declarations hidden from downstream consumers.
    markExperimentOnly =
        ci->invocation.globalOptions.experimentalMode && IsStdOrStdxPackageModule(root.fullPackageName);
    for (auto& file : root.files) {
        HandleFileConditionalCompilation(*file.get());
        if (file->hasMacro) {
            // update hasMacro flag
            file->hasMacro = false;
            auto action = [&file](Ptr<Node> curNode) -> VisitAction {
                if (curNode->astKind == ASTKind::MACRO_EXPAND_DECL || curNode->astKind == ASTKind::MACRO_EXPAND_EXPR ||
                    curNode->astKind == ASTKind::MACRO_EXPAND_PARAM) {
                    file->hasMacro = true;
                    return VisitAction::STOP_NOW;
                }
                return VisitAction::WALK_CHILDREN;
            };
            Walker astWalker(file, action);
            astWalker.Walk();
        }
    }
}

namespace {
// Match the `@When` conditions that gate the std's experimental local-mode API. A declaration
// is marked when its condition implies `local_mode_api == "on"`: the exact equality, a
// parenthesized form of it, or a conjunction that contains such a condition. An OR only
// qualifies when both operands qualify, because the declaration would otherwise also exist
// when local mode is off.
bool IsExperimentOnlyWhenCondition(const Expr& condition)
{
    const Expr* cur = &condition;
    while (cur->astKind == ASTKind::PAREN_EXPR) {
        auto& pe = static_cast<const ParenExpr&>(*cur);
        if (pe.expr == nullptr) {
            return false;
        }
        cur = pe.expr.get();
    }
    if (cur->astKind != ASTKind::BINARY_EXPR) {
        return false;
    }
    auto& be = static_cast<const BinaryExpr&>(*cur);
    if (be.leftExpr == nullptr || be.rightExpr == nullptr) {
        return false;
    }
    if (be.op == TokenKind::AND) {
        return IsExperimentOnlyWhenCondition(*be.leftExpr) || IsExperimentOnlyWhenCondition(*be.rightExpr);
    }
    if (be.op == TokenKind::OR) {
        return IsExperimentOnlyWhenCondition(*be.leftExpr) && IsExperimentOnlyWhenCondition(*be.rightExpr);
    }
    if (be.op != TokenKind::EQUAL) {
        return false;
    }
    if (be.leftExpr->astKind != ASTKind::REF_EXPR || be.rightExpr->astKind != ASTKind::LIT_CONST_EXPR) {
        return false;
    }
    auto& left = static_cast<const RefExpr&>(*be.leftExpr);
    auto& right = static_cast<const LitConstExpr&>(*be.rightExpr);
    return left.ref.identifier.Val() == "local_mode_api" && right.kind == LitConstKind::STRING &&
        right.stringValue == "on";
}

bool HasExperimentOnlyGate(const std::vector<OwnedPtr<Annotation>>& annotations)
{
    return std::any_of(annotations.begin(), annotations.end(), [](const auto& anno) {
        return anno->kind == AnnotationKind::WHEN && anno->condExpr != nullptr &&
            IsExperimentOnlyWhenCondition(*anno->condExpr);
    });
}
} // namespace

template <typename T> bool ConditionalCompilationImpl::EvalNodeCondition(Ptr<T> node)
{
    // Eval condition.
    auto evalResult = true;
    if constexpr (std::is_same_v<T, Decl>) {
        // Mark declarations gated by `@When[local_mode_api == "on"]` (an experimental feature)
        // before the annotation is erased, so CJO importers can filter them out unless
        // experimental features are enabled downstream. Only a compilation that enables
        // experimental features produces the marker: 'local_mode_api' is a user-defined --cfg
        // condition, so an unrelated package built without '--experimental' may reuse the name
        // for its own purpose and must not make downstream consumers drop its symbols. The
        // official std/stdx local-mode builds always pass '--experimental'.
        // This marking should be removed once local mode is delivered as an official feature
        // (no longer controlled by '--experimental').
        if (markExperimentOnly && HasExperimentOnlyGate(node->annotations)) {
            node->EnableAttr(Attribute::EXPERIMENT_ONLY);
        }
    }
    auto filterPred = [this, &evalResult](const auto& anno) -> bool {
        if (anno->kind != AnnotationKind::WHEN) {
            return false;
        }
        if (anno->condExpr == nullptr) {
            (void)ci->diag.DiagnoseRefactor(
                DiagKindRefactor::conditional_compilation_not_have_condition_expr, anno->begin);
            return true;
        }
        evalResult = EvalConditionExpr(anno->condExpr.operator*());
        return true;
    };
    Utils::EraseIf(node->annotations, filterPred);
    return evalResult;
};

void ConditionalCompilationImpl::HandleFileConditionalCompilation(File& file)
{
    auto pred = [this](Ptr<Node> node) -> bool {
        if (auto decl = DynamicCast<Decl*>(node); decl) {
            return EvalNodeCondition<Decl>(decl);
        } else if (auto import = DynamicCast<ImportSpec*>(node); import) {
            return EvalNodeCondition<ImportSpec>(import);
        } else if (auto mc = DynamicCast<MacroExpandExpr*>(node); mc) {
            return EvalNodeCondition<MacroExpandExpr>(mc);
        }
        return true;
    };
    // Remove Nodes.
    auto conditionalAction = [&pred](Ptr<Node> curNode) -> VisitAction {
        switch (curNode->astKind) {
            case ASTKind::FILE: {
                auto file = StaticAs<ASTKind::FILE>(curNode);
                Utils::EraseIf(file->imports, std::not_fn(pred));
                Utils::EraseIf(file->decls, std::not_fn(pred));
                break;
            }
            case ASTKind::INTERFACE_BODY: {
                auto ib = StaticAs<ASTKind::INTERFACE_BODY>(curNode);
                Utils::EraseIf(ib->decls, std::not_fn(pred));
                break;
            }
            case ASTKind::CLASS_BODY: {
                auto cb = StaticAs<ASTKind::CLASS_BODY>(curNode);
                Utils::EraseIf(cb->decls, std::not_fn(pred));
                break;
            }
            case ASTKind::STRUCT_BODY: {
                auto sb = StaticAs<ASTKind::STRUCT_BODY>(curNode);
                Utils::EraseIf(sb->decls, std::not_fn(pred));
                break;
            }
            case ASTKind::ENUM_DECL: {
                auto ed = StaticAs<ASTKind::ENUM_DECL>(curNode);
                Utils::EraseIf(ed->members, std::not_fn(pred));
                Utils::EraseIf(ed->constructors, std::not_fn(pred));
                break;
            }
            case ASTKind::EXTEND_DECL: {
                auto ed = StaticAs<ASTKind::EXTEND_DECL>(curNode);
                Utils::EraseIf(ed->members, std::not_fn(pred));
                break;
            }
            case ASTKind::PROP_DECL: {
                auto pd = StaticAs<ASTKind::PROP_DECL>(curNode);
                Utils::EraseIf(pd->setters, std::not_fn(pred));
                Utils::EraseIf(pd->getters, std::not_fn(pred));
                break;
            }
            case ASTKind::FUNC_PARAM_LIST: {
                auto fpl = StaticAs<ASTKind::FUNC_PARAM_LIST>(curNode);
                Utils::EraseIf(fpl->params, std::not_fn(pred));
                break;
            }
            case ASTKind::BLOCK: {
                auto block = StaticAs<ASTKind::BLOCK>(curNode);
                Utils::EraseIf(block->body, std::not_fn(pred));
                break;
            }
            case ASTKind::MACRO_EXPAND_DECL:
            case ASTKind::MACRO_EXPAND_EXPR:
            case ASTKind::MACRO_EXPAND_PARAM:
                return VisitAction::SKIP_CHILDREN;
            default:
                break;
        }
        return VisitAction::WALK_CHILDREN;
    };

    Walker astWalker(&file, conditionalAction);
    astWalker.Walk();
}

ConditionalCompilation::ConditionalCompilation(CompilerInstance* ci) : impl{new ConditionalCompilationImpl{ci}} {}
ConditionalCompilation::~ConditionalCompilation()
{
    delete impl;
}
void ConditionalCompilation::HandleConditionalCompilation(const Package& root) const
{
    impl->HandleConditionalCompilation(root);
}
void ConditionalCompilation::HandleFileConditionalCompilation(File& file) const
{
    impl->HandleFileConditionalCompilation(file);
}

std::optional<std::string> ConditionalCompilationImpl::GetRelatedInfo(const std::string& target) const
{
    // only used in this function
    const std::map<const std::string, std::function<std::string()>> conditionMap = {
        {ARCH_STR, [this]() -> std::string { return GetArchType(); }},
        {BACKEND_STR, [this]() -> std::string { return GetBackendType(); }},
        {CJC_VERSION_STR, [this]() -> std::string { return GetCJCVersion(); }},
        {DEBUG_STR, [this]() -> std::string { return GetDebug(); }},
        {ENV_STR, [this]() -> std::string { return GetEnv(); }},
        {TEST_STR, [this]() -> std::string { return GetTest(); }},
        {OS_STR, [this]() -> std::string { return GetOSType(); }},
    };
    std::optional<std::string> ret;
    if (conditionMap.find(target) != conditionMap.end()) {
        ret = conditionMap.at(target)();
    } else {
        ret = GetUserDefinedInfoByName(target);
    }
    return ret;
}