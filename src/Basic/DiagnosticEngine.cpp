// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the DiagnosticEngine related classes.
 */
#include "DiagnosticEngineImpl.h"

#include <initializer_list>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include "cangjie/Basic/DiagnosticEmitter.h"
#include "cangjie/Basic/DiagnosticEngine.h"
#include "cangjie/Basic/DiagnosticJsonFormatter.h"
#include "cangjie/Basic/Print.h"
#include "cangjie/Utils/CheckUtils.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Cangjie {
#if defined(ERROR)
#undef ERROR
#endif
namespace {
/**
 * This is class to keep diagnostic data for single error.
 * Format of one diagnostic like:
 * ```
 * error: `error message'
 *  ==> file.cj:line:column
 *   |      source code 1
 *   |      ^^^^^^^^^^^^^ 'mainHint'
 *   |    source code 2            source code 3
 *   |    ~~~~~~ `otherHint 1`       ~~~~~~ 'otherHint 2`
 * ```
 * note: the 'error message' and 'mainHint' share same source code position. the 'otherHints' need register new position
 *       if it has.
 * */
struct ErrorData {
    std::string_view message;
    std::string_view mainHint{};
    // Aggregate initialization extends the backing arrays' lifetime to that of ERROR_DATA.
    std::initializer_list<std::string_view> otherHints{};
};

constexpr ErrorData ERROR_DATA[] = {
#define ERROR(Kind, ...) {__VA_ARGS__},
#define WARNING(Kind, Group, ...) {__VA_ARGS__},
#include "cangjie/Basic/DiagRefactor/DiagnosticAll.def"
#undef WARNING
#undef ERROR
};

constexpr std::string_view DIAG_KIND_STR[] = {
#define NOTE(Kind, Info) #Kind,
#define ERROR(Kind, Info) #Kind,
#define WARNING(Kind, Group, Info) #Kind,
#include "cangjie/Basic/DiagnosticsAll.def"
#undef ERROR
#undef WARNING
#undef NOTE
};

constexpr DiagSeverity DIAG_SEVERITIES[] = {
#define ERROR(Kind, Info) DiagSeverity::DS_ERROR,
#define NOTE(Kind, Info) DiagSeverity::DS_NOTE,
#define WARNING(Kind, Group, Info) DiagSeverity::DS_WARNING,
#include "cangjie/Basic/DiagnosticsAll.def"
#undef ERROR
#undef WARNING
#undef NOTE
};

constexpr std::string_view DIAG_MESSAGES[] = {
#define ERROR(Kind, Info) Info,
#define WARNING(Kind, Group, Info) Info,
#define NOTE(Kind, Info) Info,
#include "cangjie/Basic/DiagnosticsAll.def"
#undef ERROR
#undef WARNING
#undef NOTE
};

constexpr WarnGroup WARN_GROUPS[] = {
#define ERROR(Kind, ...) WarnGroup::NONE,
#define WARNING(Kind, Group, ...) WarnGroup::Group,
#define NOTE(Kind, Info) WarnGroup::NONE,
#include "cangjie/Basic/DiagnosticsAll.def"
#undef WARNING
#undef ERROR
#undef NOTE
};

constexpr DiagSeverity R_DIAG_SEVERITIES[] = {
#define ERROR(Kind, ...) DiagSeverity::DS_ERROR,
#define WARNING(Kind, ...) DiagSeverity::DS_WARNING,
#include "cangjie/Basic/DiagRefactor/DiagnosticAll.def"
#undef WARNING
#undef ERROR
};

constexpr WarnGroup R_WARN_GROUPS[] = {
#define ERROR(Kind, ...) WarnGroup::NONE,
#define WARNING(Kind, Group, ...) WarnGroup::Group,
#include "cangjie/Basic/DiagRefactor/DiagnosticAll.def"
#undef WARNING
#undef ERROR
};

constexpr std::string_view WARN_GROUP_DESCRS[] = {
#define WARN_GROUP(DESCR, KIND) DESCR,
#include "cangjie/Basic/DiagRefactor/DiagnosticWarnGroupKind.def"
#undef WARN_GROUP
};

constexpr std::string_view RE_DIAG_KIND_STR[] = {
#define ERROR(Kind, ...) #Kind,
#define WARNING(Kind, ...) #Kind,
#include "cangjie/Basic/DiagRefactor/DiagnosticAll.def"
#undef WARNING
#undef ERROR
};

constexpr size_t DIAG_COUNT = static_cast<size_t>(DiagKind::sema_diag_end) + 1;
constexpr size_t RE_DIAG_COUNT = static_cast<size_t>(DiagKindRefactor::sema_diag_end) + 1;
static_assert(std::size(DIAG_KIND_STR) == DIAG_COUNT);
static_assert(std::size(DIAG_MESSAGES) == DIAG_COUNT);
static_assert(std::size(DIAG_SEVERITIES) == DIAG_COUNT);
static_assert(std::size(WARN_GROUPS) == DIAG_COUNT);
static_assert(std::size(RE_DIAG_KIND_STR) == RE_DIAG_COUNT);
static_assert(std::size(ERROR_DATA) == RE_DIAG_COUNT);
static_assert(std::size(R_DIAG_SEVERITIES) == RE_DIAG_COUNT);
static_assert(std::size(R_WARN_GROUPS) == RE_DIAG_COUNT);
static_assert(std::size(WARN_GROUP_DESCRS) == static_cast<size_t>(WarnGroup::UNGROUPED));

constexpr DiagColor GetSeverityColor(DiagSeverity severity)
{
    return severity == DiagSeverity::DS_WARNING ? DiagColor::YELLOW : DiagColor::RED;
}
} // namespace

Diagnostic::Diagnostic(Position s, Position e, DiagKind kind)
    : start(s), end(e), kind(kind), rKind(DiagKindRefactor::parse_diag_begin)
{
    const auto index = static_cast<size_t>(kind);
    CJC_ASSERT(index < DIAG_COUNT);
    diagSeverity = DIAG_SEVERITIES[index];
    diagCategory = GetDiagnoseCategory(kind);
    warnGroup = WARN_GROUPS[index];
}

Diagnostic::Diagnostic()
{
    const auto index = static_cast<size_t>(kind);
    CJC_ASSERT(index < DIAG_COUNT);
    diagSeverity = DIAG_SEVERITIES[index];
    diagCategory = GetDiagnoseCategory(kind);
    warnGroup = WARN_GROUPS[index];
}

Diagnostic::Diagnostic(bool refactor, const Range& range, DiagKindRefactor kind, std::vector<std::string> arguments)
    : isRefactor(refactor), rKind(kind)
{
    const auto index = static_cast<size_t>(kind);
    CJC_ASSERT(index < RE_DIAG_COUNT);
    const auto& data = ERROR_DATA[index];
    diagSeverity = R_DIAG_SEVERITIES[index];
    warnGroup = R_WARN_GROUPS[index];
    errorMessage = InsertArguments(data.message, arguments);
    mainHint = IntegratedString{range, std::string{data.mainHint}, GetSeverityColor(diagSeverity)};
    diagCategory = GetDiagnoseCategory(kind);
}

std::string_view Diagnostic::GetDiagKindName() const
{
    if (isRefactor && !isConvertedToRefactor) {
        const auto index = static_cast<size_t>(rKind);
        return index < RE_DIAG_COUNT ? RE_DIAG_KIND_STR[index] : std::string_view{};
    }
    const auto index = static_cast<size_t>(kind);
    return index < DIAG_COUNT ? DIAG_KIND_STR[index] : std::string_view{};
}

std::string_view Diagnostic::GetWarnGroupDescription() const
{
    if (warnGroup == WarnGroup::NONE) {
        return "none";
    }
    if (warnGroup == WarnGroup::UNGROUPED) {
        return "ungrouped";
    }
    const auto index = static_cast<size_t>(warnGroup);
    CJC_ASSERT(index < std::size(WARN_GROUP_DESCRS));
    return WARN_GROUP_DESCRS[index];
}

size_t HashForPosition(const Position& pos)
{
    return static_cast<size_t>(pos.fileID) ^ (static_cast<size_t>(pos.line) << 10u) ^
        (static_cast<size_t>(pos.column) << 20u);
}

size_t Range::Hash() const
{
    #ifdef __arm__
        // For arm32, we use a different hash function because original shift-XOR
        // method is more prone to collisions on 32-bit platforms.
        size_t beginHash = HashForPosition(begin);
        size_t endHash = HashForPosition(end);
        // Golden ratio magic constant for better hash mixing
        constexpr size_t GOLDEN_RATIO_HASH_CONSTANT = 0x9e3779b9;
        // combine the two hashes using a common technique to reduce collisions
        return beginHash ^ (endHash + GOLDEN_RATIO_HASH_CONSTANT + (beginHash << 6u) + (beginHash >> 2u));
    #else
        return (static_cast<size_t>(begin.fileID)) ^ (static_cast<size_t>(begin.line) << 8u) ^
        (static_cast<size_t>(begin.column) << 16u) ^ (static_cast<size_t>(begin.fileID) << 24u) ^
        (static_cast<size_t>(begin.line) << 32u) ^ (static_cast<size_t>(begin.column) << 40u);
    #endif
}

Range MakeRange(const Position& begin, Position end)
{
    // The fileID of position may be different, may come from the macro definition or from the macrocall.
    if (begin.fileID != end.fileID) {
        end = begin + 1;
    }
    return Range(begin, end);
}

Range MakeRange(const Position& identifierPos, const std::string& identifier)
{
    return MakeRange(identifierPos, identifierPos + identifier.size());
}

Range MakeRange(const Identifier& id)
{
    return MakeRange(id.Begin(), id.End());
}

DiagCategory Diagnostic::GetDiagnoseCategory(DiagKind diagKind)
{
    DiagCategory dc = DiagCategory::OTHER;
#define GET_CATE(kind, KIND)                                                                                           \
    do {                                                                                                               \
        if (diagKind > DiagKind::kind##_diag_begin && diagKind < DiagKind::kind##_diag_end) {                          \
            dc = DiagCategory::KIND;                                                                                   \
        }                                                                                                              \
    } while (0)
    GET_CATE(chir, CHIR);
    GET_CATE(macro_expand, MACRO_EXPAND);
    GET_CATE(sema, SEMA);
#undef GET_CATE
    return dc;
}

struct DiagRange {
    DiagKindRefactor start;
    DiagKindRefactor end;
    DiagCategory category;
};

DiagCategory Diagnostic::GetDiagnoseCategory(DiagKindRefactor diagKind)
{
    // This kind sits inside the sema ordinal range so existing codes stay put.
    // It is still a driver error.
    if (diagKind == DiagKindRefactor::driver_same_file_name_in_different_directories) {
        return DiagCategory::OTHER;
    }
    static const std::array<DiagRange, 11> RANGES = {{
        {DiagKindRefactor::lex_diag_begin, DiagKindRefactor::lex_diag_end, DiagCategory::LEX},
        {DiagKindRefactor::parse_diag_begin, DiagKindRefactor::parse_diag_end, DiagCategory::PARSE},
        {DiagKindRefactor::sema_diag_begin, DiagKindRefactor::sema_diag_end, DiagCategory::SEMA},
        {DiagKindRefactor::chir_diag_begin, DiagKindRefactor::chir_diag_end, DiagCategory::CHIR},
        {DiagKindRefactor::import_package_diag_begin, DiagKindRefactor::import_package_diag_end,
            DiagCategory::IMPORT_PACKAGE},
        {DiagKindRefactor::module_diag_begin, DiagKindRefactor::module_diag_end, DiagCategory::MODULE},
        {DiagKindRefactor::driver_diag_begin, DiagKindRefactor::driver_diag_end, DiagCategory::OTHER},
        {DiagKindRefactor::incremental_compilation_diag_begin, DiagKindRefactor::incremental_compilation_diag_end,
            DiagCategory::OTHER},
        {DiagKindRefactor::parse_query_diag_begin, DiagKindRefactor::parse_query_diag_end, DiagCategory::PARSE_QUERY},
        {DiagKindRefactor::frontend_diag_begin, DiagKindRefactor::frontend_diag_end, DiagCategory::OTHER},
        {DiagKindRefactor::conditional_compilation_diag_begin, DiagKindRefactor::conditional_compilation_diag_end,
            DiagCategory::CONDITIONAL_COMPILATION},
    }};

    for (const auto& range : RANGES) {
        if (diagKind > range.start && diagKind < range.end) {
            return range.category;
        }
    }

    CJC_ABORT();
    return DiagCategory::OTHER;
}

bool Diagnostic::IsValid() const
{
    // only focus `mainHint`'s range, which is used by lsp
    return !mainHint.range.HasZero() &&
        std::none_of(subDiags.begin(), subDiags.end(), [](auto& subDiag) { return subDiag.mainHint.range.HasZero(); });
}

Position Diagnostic::GetBegin()
{
    if (!start.IsZero()) {
        return start;
    }
    return mainHint.range.begin;
}

Position Diagnostic::GetEnd()
{
    if (!end.IsZero()) {
        return end;
    }
    return mainHint.range.end;
}

std::string Diagnostic::GetErrorMessage()
{
    if (!diagMessage.empty()) {
        return diagMessage;
    }
    return errorMessage;
}

DiagCategory Diagnostic::GetDiagCategory() const
{
    return diagCategory;
}

int Diagnostic::GetDiagKind() const
{
    if (isRefactor && !isConvertedToRefactor) {
        // Offset refactored diagnostic codes by the last legacy diagnostic kind.
        return static_cast<int>(DiagKind::sema_diag_end) + static_cast<int>(rKind);
    }
    return static_cast<int>(kind);
}

std::string Diagnostic::InsertArguments(std::string_view message, const std::vector<std::string>& arguments)
{
    std::string rawString{message};
    if (rawString == "") {
        return rawString;
    }
    auto formatPos = rawString.find("%s");
    size_t index = 0;
    while (formatPos != std::string::npos) {
        CJC_ASSERT(index < arguments.size());
        (void)rawString.replace(formatPos, std::string("%s").size(), arguments[index]);
        formatPos += arguments[index].size();
        index++;
        formatPos = rawString.find("%s", formatPos);
    }
    CJC_ASSERT(index == arguments.size());
    return rawString;
}

void Diagnostic::HandleBadOtherHints()
{
    if (otherHints.empty()) {
        return;
    }
    for (auto it = otherHints.begin(); it != otherHints.end();) {
        if (it->range.begin.fileID == mainHint.range.begin.fileID) {
            ++it;
        } else {
            subDiags.emplace_back(it->range, it->str);
            it = otherHints.erase(it);
        }
    }
}

DiagnosticBuilder::DiagnosticBuilder(DiagnosticEngine& diag, Diagnostic diagnostic)
    : diagnostic(std::move(diagnostic)), diag(&diag)
{
}

DiagnosticBuilder::DiagnosticBuilder(DiagnosticBuilder&& p)
    : diagnostic(std::move(p.diagnostic)), diag(std::exchange(p.diag, nullptr))
{
}

DiagnosticBuilder& DiagnosticBuilder::operator=(DiagnosticBuilder&& p)
{
    if (this == &p) {
        return *this;
    }
    // Finish the previous diagnostic with its original engine.
    DiagnosticBuilder previous(std::move(*this));
    diagnostic = std::move(p.diagnostic);
    diag = std::exchange(p.diag, nullptr);
    return *this;
}

DiagnosticBuilder::~DiagnosticBuilder()
{
    if (!diag) {
        return;
    }
#ifndef CANGJIE_ENABLE_GCOV
    try {
#endif
        if (!diag->GetEnableDiagnose()) {
            auto storedDiags = diag->ConsumeStoredDiags();
            storedDiags.emplace_back(diagnostic);
            diag->SetStoredDiags(std::move(storedDiags));
            return;
        }
        if (!diagnostic.isRefactor) {
            diag->ConvertArgsToDiagMessage(diagnostic);
            if (diag->DiagFilter(diagnostic)) {
                return;
            }
            if (diagnostic.kind == DEFAULT_KIND) {
                return;
            }
        }
        // No error will be reported during semantic analysis of code in macroCall.
        if (diagnostic.isInMacroCall) {
            return;
        }
        diag->HandleDiagnostic(diagnostic);
#ifndef CANGJIE_ENABLE_GCOV
    } catch (...) {
        CJC_ABORT();
    }
#endif
}

void DiagnosticBuilder::AddHint(const Range& range, std::vector<std::string>& arguments)
{
    diag->CheckRange(diagnostic.GetDiagCategory(), range);

    const auto& hints = ERROR_DATA[static_cast<size_t>(diagnostic.rKind)].otherHints;
    const auto index = diagnostic.otherHints.size();
    if (index >= hints.size()) {
        CJC_ASSERT(arguments.size() <= 1);
        auto str = arguments.empty() ? "" : arguments.front();
        diagnostic.otherHints.emplace_back(range, str, OTHER_HINT_COLOR);
        return;
    }
    diagnostic.otherHints.emplace_back(range, Diagnostic::InsertArguments(hints.begin()[index], arguments),
        OTHER_HINT_COLOR);
}

void DiagnosticBuilder::AddNote(const SubDiagnostic& sub)
{
    diag->CheckRange(diagnostic.GetDiagCategory(), sub.mainHint.range);

    for (auto& hint : sub.otherHints) {
        diag->CheckRange(diagnostic.GetDiagCategory(), hint.range);
    }

    for (auto& substitution : sub.help.substitutions) {
        diag->CheckRange(diagnostic.GetDiagCategory(), substitution.range);
    }

    diagnostic.subDiags.push_back(sub);
}

void DiagnosticBuilder::AddNote(const Range& range, const std::string& note)
{
    diag->CheckRange(diagnostic.GetDiagCategory(), range);
    SubDiagnostic subDiag(range, note);
    AddNote(subDiag);
}

void DiagnosticBuilder::AddNote(const Position& pos, const std::string& note)
{
    auto end = pos == DEFAULT_POSITION ? pos : pos + 1;
    AddNote(MakeRange(pos, end), note);
}

void DiagnosticBuilder::AddNote(const AST::Node& node, const std::string& note)
{
    auto range = MakeRange(node.begin, node.end);
    diag->CheckRange(diagnostic.GetDiagCategory(), range);
    SubDiagnostic subDiag(range, note);
    subDiag.SetNodeSubDiagAt(&node);
    AddNote(subDiag);
}

void DiagnosticBuilder::AddNote(const AST::Node& node, const Range& range, const std::string& note)
{
    diag->CheckRange(diagnostic.GetDiagCategory(), range);
    auto newRange = MakeRange(node.GetMacroCallPos(range.begin), node.GetMacroCallPos(range.end, true));
    SubDiagnostic subDiag(newRange, note);
    subDiag.SetNodeSubDiagAt(&node);
    AddNote(subDiag);
}

void DiagnosticBuilder::AddNote(const std::string& note)
{
    SubDiagnostic subDiag(note);
    AddNote(subDiag);
}

void DiagnosticBuilder::AddHelp(const DiagHelp& help)
{
    for (auto& sub : help.substitutions) {
        diag->CheckRange(diagnostic.GetDiagCategory(), sub.range);
    }
    diagnostic.helps.push_back(help);
}
void DiagnosticEngineImpl::RegisterHandler(std::unique_ptr<DiagnosticHandler>&& h)
{
    handler = std::move(h);
}

void DiagnosticEngineImpl::IncreaseErrorCount(DiagCategory category)
{
    firstErrorCategoryMtx.lock();
    if (!firstErrorCategory.has_value() || category < firstErrorCategory.value()) {
        firstErrorCategory = category;
    }
    firstErrorCategoryMtx.unlock();
    mux.lock();
    countByCategory[category].first = countByCategory[category].first + 1;
    mux.unlock();
    IncreaseErrorCount();
}

void DiagnosticEngineImpl::IncreaseWarningCount(DiagCategory category)
{
    mux.lock();
    countByCategory[category].second = countByCategory[category].second + 1;
    warningCount++;
    mux.unlock();
}

void DiagnosticEngineImpl::IncreaseErrorCount()
{
    mux.lock();
    errorCount++;
    mux.unlock();
}

uint64_t DiagnosticEngineImpl::GetWarningCount()
{
    [[maybe_unused]] std::lock_guard<std::mutex> guard(firstErrorCategoryMtx);
    [[maybe_unused]] std::lock_guard<std::mutex> countGuard(mux);
    if (firstErrorCategory.has_value()) {
        uint64_t cnt = 0;
        // For warning, the count is total from start to first error category.
        for (auto i = 0; i <= static_cast<int>(firstErrorCategory.value()); i++) {
            cnt += countByCategory[static_cast<DiagCategory>(i)].second;
        }
        return cnt;
    }
    return warningCount;
}

uint64_t DiagnosticEngineImpl::GetErrorCount()
{
    [[maybe_unused]] std::lock_guard<std::mutex> guard(firstErrorCategoryMtx);
    [[maybe_unused]] std::lock_guard<std::mutex> countGuard(mux);
    if (firstErrorCategory.has_value()) {
        // For warning, the count is number of first error category.
        if (auto iter = countByCategory.find(firstErrorCategory.value()); iter != countByCategory.end()) {
            return iter->second.first;
        }
    }
    return 0;
}

void DiagnosticEngine::RegisterHandler(DiagFormat format)
{
#if defined __GNUC__ && not defined __clang__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wswitch-default"
#endif
    switch (format) {
        case DiagFormat::JSON: {
            auto h = std::make_unique<CompilerDiagnosticHandler>(*this, true, true);
            RegisterHandler(std::move(h));
            break;
        }
        case DiagFormat::NO_COLOR: {
            auto h = std::make_unique<CompilerDiagnosticHandler>(*this, true);
            RegisterHandler(std::move(h));
            break;
        }
        case DiagFormat::DEFAULT: {
            auto h = std::make_unique<CompilerDiagnosticHandler>(*this);
            RegisterHandler(std::move(h));
            break;
        }
        default:
            CJC_ABORT();
    }
#if defined __GNUC__ && not defined __clang__
#pragma GCC diagnostic pop
#endif
}

bool DiagnosticEngineImpl::IsSupressedUnusedMain(const Diagnostic& diagnostic) noexcept
{
    return warningOption->IsSuppressed(static_cast<size_t>(WarnGroup::UNUSED_MAIN)) &&
        diagnostic.rKind == DiagKindRefactor::chir_dce_unused_function_main;
}

void DiagnosticEngineImpl::HandleDiagnostic(Diagnostic& diagnostic) noexcept
{
    if (!enableDiagnose) {
        return;
    }
    if (diagnostic.diagSeverity == DiagSeverity::DS_WARNING) {
        CJC_ASSERT(diagnostic.warnGroup != WarnGroup::NONE);
        if (disableWarning || warningOption->IsSuppressed(static_cast<size_t>(diagnostic.warnGroup)) ||
            IsSupressedUnusedMain(diagnostic)) {
            return;
        } else if (diagnostic.warnGroup != WarnGroup::UNGROUPED) {
            std::string warnGroupName{diagnostic.GetWarnGroupDescription()};
            auto msg = "this warning can be suppressed by setting the compiler option `-Woff " + warnGroupName + "`";
            auto note = SubDiagnostic(msg);
            diagnostic.subDiags.push_back(note);
        }
    }
    CJC_ASSERT(handler);

    transactionMutex.lock();
    if (isInTransaction[std::this_thread::get_id()]) {
        // if diagnosticEngine is in a transaction,
        // whole diagnostics in this transaction will be stored in transactionMap temporarily until `Commit` is called
        transactionMap[std::this_thread::get_id()].emplace_back(diagnostic);
        transactionMutex.unlock();
    } else {
        transactionMutex.unlock();
        handler->HandleDiagnose(diagnostic);
    }
}

void DiagnosticEngineImpl::Prepare()
{
    transactionMutex.lock();
    CJC_ASSERT(!isInTransaction[std::this_thread::get_id()]);

    isInTransaction[std::this_thread::get_id()] = true;
    transactionMap[std::this_thread::get_id()].clear();
    transactionMutex.unlock();
}

void DiagnosticEngineImpl::Commit()
{
    transactionMutex.lock();
    CJC_ASSERT(isInTransaction[std::this_thread::get_id()]);
    auto& cachedDiagnostic = transactionMap[std::this_thread::get_id()];
    for (auto& diagnostic : cachedDiagnostic) {
        handler->HandleDiagnose(diagnostic);
    }
    transactionMap.erase(std::this_thread::get_id());
    isInTransaction.erase(std::this_thread::get_id());
    transactionMutex.unlock();
}

void DiagnosticEngineImpl::ClearTransaction()
{
    transactionMutex.lock();
    CJC_ASSERT(isInTransaction[std::this_thread::get_id()]);
    transactionMap.erase(std::this_thread::get_id());
    isInTransaction.erase(std::this_thread::get_id());
    transactionMutex.unlock();
}

std::string DiagnosticEngineImpl::GetArgStr(
    char formatChar, std::vector<DiagArgument>& formatArgs, unsigned long index, Diagnostic& diagnostic)
{
    switch (formatChar) {
        case 'd':
            if (auto val = std::get_if<int>(&formatArgs[index].arg)) {
                return std::to_string(*val);
            } else {
                Errorln("The num ", index, "format parameter does not match");
            }
            break;
        case 's':
            if (auto val = std::get_if<std::string>(&formatArgs[index].arg)) {
                if (val->empty()) {
                    diagnostic.kind = DEFAULT_KIND;
                }
                return *val;
            } else {
                Errorln("The num ", index, "format parameter does not match");
            }
            break;
        case 'c':
            if (auto val = std::get_if<char>(&formatArgs[index].arg); val) {
                return std::string(1, *val);
            } else {
                Errorln("The num ", index, "format parameter does not match");
            }
            break;
        case 'p':
            if (auto val = std::get_if<Position>(&formatArgs[index].arg); val) {
                return GetSourceManager().GetSource((*val).fileID).path + ":" + std::to_string((*val).line) + ":" +
                    std::to_string((*val).column);
            } else {
                Errorln("The num ", index, "format parameter does not match");
            }
            break;
        default:
            Errorln("%", formatChar, " is illegal format");
            break;
    }
    return {};
}

void DiagnosticEngineImpl::ConvertArgsToDiagMessage(Diagnostic& diagnostic) noexcept
{
    std::string formatStr = std::string(DIAG_MESSAGES[static_cast<size_t>(diagnostic.kind)]);
    // C string format length, like length of '%f', '%d'.
    const static size_t formatLens = 2;
    uint8_t index = 0;
    auto formatPos = formatStr.find('%');
    auto& formatArgs = diagnostic.args;
    while (formatPos != std::string::npos) {
        if (index >= formatArgs.size()) {
            break;
        }
        if (formatPos + 1 >= formatStr.size()) {
            return;
        }
        std::string argStr = GetArgStr(formatStr[formatPos + 1], formatArgs, index, diagnostic);
        if (!argStr.empty()) {
            (void)formatStr.replace(formatPos, formatLens, argStr);
            formatPos += argStr.size();
        }
        index++;
        formatPos = formatStr.find('%', formatPos);
    }
    diagnostic.diagMessage = formatStr;
    for (auto& note : diagnostic.notes) {
        ConvertArgsToDiagMessage(note);
    }
}

void DiagnosticEngineImpl::CheckRange(DiagCategory cate, const Range& range)
{
    // if Parse/Lex Stage has errors, even though the `range` in follow-up phases `HasZero`.
    // the `InternalError` is skipped.
    auto checkZero = [this, &range]() {
        // check DEFAULT_POSITION for libast before emit message
        if (checkRangeErrorCodeRatherICE) {
            if (range.begin.IsZero() || range.end.IsZero()) {
                diagEngineErrorCode = DiagEngineErrorCode::DIAG_RANGE_ERROR;
                return;
            }
        }
        if (range.begin.IsZero()) {
            InternalError("begin of range is zero");
        }
        if (range.end.IsZero()) {
            InternalError("end of range is zero");
        }
    };
    if (cate == DiagCategory::LEX || cate == DiagCategory::PARSE) {
        // Parse/Lex 's error always be checked. (in a way of InternalError)
        checkZero();
        return;
    }

    std::lock_guard<std::mutex> guard(mux);
    if ((countByCategory.count(DiagCategory::LEX) == 0 || countByCategory[DiagCategory::LEX].first == 0) &&
        (countByCategory.count(DiagCategory::PARSE) == 0 || countByCategory[DiagCategory::PARSE].first == 0)) {
        // only Parse/Lex doesn't have errors, check the range in follow-up phases' diagnose.
        checkZero();
        return;
    }
}

void DiagnosticEngineImpl::Reset()
{
    {
        std::scoped_lock lock(mux, firstErrorCategoryMtx, transactionMutex);
        errorCount = 0;
        warningCount = 0;
        errorPrintCount = 0;
        warningPrintCount = 0;
        countByCategory.clear();
        firstErrorCategory.reset();
        diagEngineErrorCode = DiagEngineErrorCode::NO_ERRORS;
        storedDiags.clear();
        // Discard pending diagnostics before releasing the macro locations they may reference.
        transactionMap.clear();
        pos2MacroCallDiagInfoMap.clear();
    }
    handler->Clear();
}

bool DiagnosticEngineImpl::DiagFilter(Diagnostic& diagnostic) noexcept
{
    for (auto& filter : diagFilters) {
        if (filter(diagnostic)) {
            return true;
        }
    }
    return false;
}

DiagnosticEngine::DiagnosticEngine() : impl{new DiagnosticEngineImpl{}}
{
    auto h = std::make_unique<CompilerDiagnosticHandler>(*this);
    RegisterHandler(std::move(h));
}

DiagnosticEngine::~DiagnosticEngine() noexcept
{
    delete impl;
}

std::vector<Diagnostic> DiagnosticEngineImpl::DisableDiagnose()
{
    disableDiagDeep = disableDiagDeep + 1;
    if (disableDiagDeep > 0) {
        if (enableDiagnose) {
            enableDiagnose = false;
        }
    }
    return ConsumeStoredDiags();
}

void DiagnosticEngineImpl::EnableDiagnose()
{
    if (disableDiagDeep > 0) {
        disableDiagDeep = disableDiagDeep - 1;
    }
    if (disableDiagDeep == 0) {
        if (!enableDiagnose) {
            enableDiagnose = true;
            storedDiags.clear();
        }
    }
}

void DiagnosticEngineImpl::EnableDiagnose(const std::vector<Diagnostic>& diags)
{
    EnableDiagnose();
    storedDiags = diags;
}

std::vector<Diagnostic> DiagnosticEngineImpl::ConsumeStoredDiags()
{
    std::vector<Diagnostic> stored = storedDiags;
    storedDiags.clear();
    return stored;
}

Range DiagnosticEngineImpl::MakeRealRange(
    const AST::Node& node, const Position begin, const Position end, bool begLowBound) const
{
    auto newBegin = node.GetMacroCallPos(begin, begLowBound);
    auto newEnd = node.GetMacroCallPos(end, true);
    return MakeRange(newBegin, newEnd);
}

void DiagnosticEngineImpl::SetSourceManager(SourceManager* sm)
{
    CJC_NULLPTR_CHECK(sm);
    sourceManager = sm;
}

SourceManager& DiagnosticEngineImpl::GetSourceManager() noexcept
{
    CJC_NULLPTR_CHECK(sourceManager);
    return *sourceManager;
}

void DiagnosticEngineImpl::ReportErrorAndWarningCount()
{
    if (!GetIsDumpErrCnt()) {
        return;
    }
    if (handler->GetKind() == DiagHandlerKind::COMPILER_HANDLER) {
        auto hk = static_cast<CompilerDiagnosticHandler*>(handler.get());
        if (hk->IsJsonFormat()) {
            hk->CacheTheCountInJsonFormat();
            return;
        }
    }
    auto errorCnt = GetErrorCount();
    auto errorPrintCnt = GetErrorPrintCount();
    if (errorCnt > 0) {
        WriteError(errorCnt, " error", ((errorCnt > 1) ? "s" : ""), " generated, ");
        WriteError(errorPrintCnt, " error", ((errorPrintCnt > 1) ? "s" : ""), " printed.\n");
    }
    auto warningCnt = GetWarningCount();
    auto warningPrintCnt = GetWarningPrintCount();
    if (warningCnt > 0) {
        WriteError(warningCnt, " warning", ((warningCnt > 1) ? "s" : ""), " generated, ");
        WriteError(warningPrintCnt, " warning", ((warningPrintCnt > 1) ? "s" : ""), " printed.\n");
    }
}

void DiagnosticEngineImpl::AddMacroCallNote(Diagnostic& diagnostic, const AST::Node& node, const Position& pos)
{
    if (!node.curMacroCall) {
        return;
    }
    auto pInvocation = node.curMacroCall->GetInvocation();
    if (!pInvocation) {
        return;
    }
    diagnostic.macroDiagInfo = &pInvocation->macroCallDiagInfo;
    AddMacroCallNote(diagnostic, pInvocation->macroCallDiagInfo, pos);
}

void DiagnosticEngineImpl::AddMacroCallNote(Diagnostic& diagnostic, const MacroCallDiagInfo& info, const Position& pos)
{
    // Check custom annotation
    if (info.IsCustomAnnotation()) {
        return;
    }
    diagnostic.macroDiagInfo = &info;
    auto mcBegin = info.macroCallBegin;
    std::string sevInfo = (diagnostic.diagSeverity == DiagSeverity::DS_ERROR) ? "the error" : "the warning";
    // For lsp, the error range includes only identifier.
    if (info.isForLSP) {
        auto idPosEnd = info.identifierPos + info.identifier.size();
        auto message = sevInfo + " occurs after the macro is expanded";
        (void)diagnostic.subDiags.emplace_back(MakeRange(mcBegin, idPosEnd), message);
        return;
    }

    // For cjc, display a hint message on the source code if the corresponding source code exists.
    Position originPos;
    auto key = info.isCurFile ? pos.Hash32() : static_cast<const uint32_t>(pos.column);
    if (info.isCurFile && info.originPosMap.find(key) != info.originPosMap.end()) {
        originPos = info.originPosMap.at(key);
    } else if (info.new2originPosMap.find(pos.Hash32()) != info.new2originPosMap.end()) {
        originPos = info.new2originPosMap.at(pos.Hash32());
        if (!originPos.isCurFile) {
            originPos = INVALID_POSITION;
        }
    }
    if (originPos != INVALID_POSITION && originPos != diagnostic.start &&
        originPos != diagnostic.mainHint.range.begin) {
        if (diagnostic.errorMessage.empty()) {
            diagnostic.start = originPos;
            diagnostic.end = originPos + 1;
        }
        diagnostic.mainHint.range = MakeRange(originPos, originPos + 1);
    }
    // Add macro note.
    auto message = sevInfo + " originates in the macro `" + info.fullName +
        "` (consider using `--debug-macro` for more info)";
    auto range = MakeRange(mcBegin, info.macroCallEnd);
    (void)diagnostic.subDiags.insert(diagnostic.subDiags.begin(), SubDiagnostic(range, message));
}

MacroCallDiagInfo* DiagnosticEngineImpl::FindMacroCallInfo(Position pos) const
{
    auto key = static_cast<uint64_t>(pos.Hash64());
    auto it = pos2MacroCallDiagInfoMap.lower_bound(key);
    if (it == pos2MacroCallDiagInfoMap.end() || !it->second) {
        return nullptr;
    }
    return it->second.get();
}

void DiagnosticEngineImpl::RegisterMacroCallDiagInfo(std::unique_ptr<MacroCallDiagInfo> info)
{
    if (!info) {
        return;
    }
    const auto beginKey = info->macroCallBegin.Hash64();
    const auto endKey = info->macroCallEnd.Hash64();
    pos2MacroCallDiagInfoMap[beginKey] = std::move(info);
    if (endKey != beginKey) {
        pos2MacroCallDiagInfoMap[endKey] = nullptr;
    }
}

void DiagnosticHandler::SetPrevDiag(Position pos, std::string str)
{
    mtx.lock();
    prevDiags.emplace(pos, str);
    mtx.unlock();
}

bool DiagnosticHandler::HasPrevDiag(Position pos, std::string str)
{
    auto pair = std::make_pair(pos, str);
    mtx.lock();
    bool res = prevDiags.find(pair) != prevDiags.end();
    mtx.unlock();
    return res;
}

static void ConvertOldDiagToNew(Diagnostic& d)
{
    d.isConvertedToRefactor = d.isRefactor = true;
    d.errorMessage = d.diagMessage;
    CJC_ASSERT(d.diagSeverity != DiagSeverity::DS_HINT);
    auto first = d.start;
    auto second = (d.end == DEFAULT_POSITION || d.end > d.start) ? d.end : d.start + 1;
    d.mainHint = IntegratedString{MakeRange(first, second), "", GetSeverityColor(d.diagSeverity)};
    if (!d.notes.empty()) {
        for (auto& n : d.notes) {
            first = n.start;
            second = (n.end == DEFAULT_POSITION || n.end > n.start) ? n.end : n.start + 1;
            d.subDiags.emplace_back(MakeRange(first, second), n.diagMessage);
        }
    }

    d.start = INVALID_POSITION;
    d.end = INVALID_POSITION;
    d.diagMessage.clear();
    d.notes.clear();
    d.rKind = DiagKindRefactor::lex_diag_begin;
}

bool CompilerDiagnosticHandler::SaveDiagnostics(const Diagnostic& d)
{
    static const std::vector<DiagCategory> CATEGORY_BE_SAVEED = {
        DiagCategory::LEX,
        DiagCategory::PARSE,
        DiagCategory::CONDITIONAL_COMPILATION,
        DiagCategory::IMPORT_PACKAGE,
        DiagCategory::MODULE,
        DiagCategory::MACRO_EXPAND,
        DiagCategory::SEMA,
        DiagCategory::CHIR,
        DiagCategory::OTHER,
    };
    return Utils::In(d.diagCategory, CATEGORY_BE_SAVEED) ? SaveCategoryDiagnostic(d) : true;
}

bool CompilerDiagnosticHandler::CanBeEmitted(const DiagCategory& d)
{
    // Only emit first category currently, consider remove this limitation.
    auto lock = diag.LockFirstErrorCategory();
    bool result = !diag.FirstErrorCategory() || d <= *diag.FirstErrorCategory();
    return result;
}

void CompilerDiagnosticHandler::HandleDiagnose(Diagnostic& d)
{
    // This is for unifying old and new diagnostic messages.
    if (!d.isRefactor) {
        ConvertOldDiagToNew(d);
    }
    if (HasPrevDiag(d.mainHint.range.begin, d.errorMessage)) {
        return;
    }
    SetPrevDiag(d.mainHint.range.begin, d.errorMessage);

    // Diagnostic engine can accept diag without position, like driver diagnostics.
    if (!d.mainHint.range.IsDefault()) {
        if (!jsonFormat) {
            d.HandleBadOtherHints();
        }
        if (!SaveDiagnostics(d)) {
            return;
        }
    }

    if (!CanBeEmitted(d.diagCategory)) {
        return;
    }
    if (d.diagSeverity == DiagSeverity::DS_ERROR) {
        diag.IncreaseErrorCount(d.diagCategory);
    }
    if (d.diagSeverity == DiagSeverity::DS_WARNING) {
        diag.IncreaseWarningCount(d.diagCategory);
    }
    // The lex, chir and parse is doing in parallel. So there is data race if we emit it immediately.
    // For lex, chir and parse diagnostic category: collect and emit at the same time.
    // other category: emit immediately.
    // CHIR errors without a source range bypass SaveDiagnostics and must also be emitted immediately.
    if (d.diagCategory == DiagCategory::LEX || d.diagCategory == DiagCategory::PARSE ||
        (d.diagCategory == DiagCategory::CHIR && !d.mainHint.range.IsDefault())) {
        return;
    }
    EmitDiagnose(d);
}

void CompilerDiagnosticHandler::EmitDiagnose(Diagnostic d)
{
    std::lock_guard<std::mutex> lock(emitMtx);
    if (!diag.GetIsEmitter()) {
        return;
    }
    // Check whether we have printed enough errors, i.e. amount of errors exceeded error count limit or not.
    auto maybeNumber = diag.GetMaxNumOfDiags();
    if (maybeNumber.has_value() && diag.GetErrorPrintCount() >= maybeNumber.value()) {
        return;
    }
    bool noRangeCheckError = true;
    if (jsonFormat) {
        DiagnosticJsonFormatter formatter(diag);
        diagsJsonBuff.push_back(formatter.FormatDiagnosticToJson(d));
    } else if (diag.HasSourceManager()) {
        DiagnosticEmitter tmp = DiagnosticEmitter(d, noColor, !diag.IsCheckRangeErrorCodeRatherICE(),
            outToStringStream ? strStream : std::cerr, diag.GetSourceManager());
        noRangeCheckError = tmp.Emit();
    } else {
        SourceManager sm;
        DiagnosticEmitter tmp = DiagnosticEmitter(
            d, noColor, !diag.IsCheckRangeErrorCodeRatherICE(), outToStringStream ? strStream : std::cerr, sm);
        noRangeCheckError = tmp.Emit();
    }
    if (!noRangeCheckError) {
        diag.SetDiagEngineErrorCode(DiagEngineErrorCode::DIAG_RANGE_ERROR);
    }
    if (d.diagSeverity == DiagSeverity::DS_ERROR) {
        diag.IncreaseErrorPrintCount();
    } else {
        diag.IncreaseWarningPrintCount();
    }
}

DiagnosticInfo CompilerDiagnosticHandler::GetDiagnosticInfo(Diagnostic d)
{
    DiagnosticInfo info{d.diagSeverity, d.mainHint.range, d.errorMessage};
    bool noRangeCheckError = true;
    std::ostringstream ss;
    if (diag.HasSourceManager()) {
        DiagnosticEmitter tmp = DiagnosticEmitter(d, true, !diag.IsCheckRangeErrorCodeRatherICE(),
            ss, diag.GetSourceManager());
        noRangeCheckError = tmp.Emit(true);
    } else {
        SourceManager sm;
        DiagnosticEmitter tmp = DiagnosticEmitter(
            d, true, !diag.IsCheckRangeErrorCodeRatherICE(), ss, sm);
        noRangeCheckError = tmp.Emit();
    }
    if (!noRangeCheckError) {
        diag.SetDiagEngineErrorCode(DiagEngineErrorCode::DIAG_RANGE_ERROR);
    }
    info.hint = ss.str();
    return info;
}

void CompilerDiagnosticHandler::CacheTheCountInJsonFormat()
{
    // JSON buffers are written in EmitDiagnose under emitMtx; keep this write in the same
    // synchronization domain. Callers run after macro workers have been joined.
    std::lock_guard<std::mutex> lock(emitMtx);
    DiagnosticJsonFormatter formatter(diag);
    diagNumJsonBuff = formatter.FormatDiagnosticCountToJsonString();
}

void CompilerDiagnosticHandler::EmitDiagnoseGroup()
{
    EmitCategoryDiagnostics(DiagCategory::LEX);
    // the DiagCategory::PARSE is printed only if no DiagCategory::LEX is printed
    if (diag.GetErrorPrintCount() == 0) {
        EmitCategoryDiagnostics(DiagCategory::PARSE);
    }
}

void CompilerDiagnosticHandler::EmitDiagnosesInJson() noexcept
{
    if (!diag.GetIsEmitter()) {
        return;
    }
    // EmitDiagnosesInJson is invoked after macro workers have been joined (e.g. from the engine
    // destructor); take emitMtx so buffered JSON state is read in the same synchronization
    // domain it was written in EmitDiagnose.
    std::lock_guard<std::mutex> lock(emitMtx);
    std::cerr << DiagnosticJsonFormatter::AssembleDiagnosticJsonString(diagsJsonBuff, diagNumJsonBuff);
}

std::vector<Diagnostic> CompilerDiagnosticHandler::GetCategoryDiagnosticsSortedByRange(DiagCategory cate) const
{
    auto targets = GetCategoryDiagnostic(cate);
    std::sort(targets.begin(), targets.end(), [](auto& a, auto& b) -> bool {
        auto rangeA = a.mainHint.range;
        auto rangeB = b.mainHint.range;
        if (rangeA.begin < rangeB.begin) {
            return true;
        }
        if (rangeA.begin == rangeB.begin && rangeA.end < rangeB.end) {
            return true;
        }
        return false;
    });
    return targets;
}

void CompilerDiagnosticHandler::EmitCategoryDiagnostics(DiagCategory cate)
{
    if (diagnostics.count(cate) == 0) {
        return;
    }
    if (!CanBeEmitted(cate)) {
        return;
    }
    auto targets = GetCategoryDiagnosticsSortedByRange(cate);
    for (auto& d : targets) {
        EmitDiagnose(d);
    }
    diagnostics.erase(cate);
}

void CompilerDiagnosticHandler::EmitCategoryDiagnosticInfos(DiagCategory cate, std::vector<DiagnosticInfo>& diagOut)
{
    diagOut.clear();
    if (diagnostics.count(cate) == 0) {
        return;
    }
    if (!CanBeEmitted(cate)) {
        return;
    }
    auto targets = GetCategoryDiagnosticsSortedByRange(cate);
    for (auto& d : targets) {
        diagOut.emplace_back(GetDiagnosticInfo(d));
    }
    diagnostics.erase(cate);
}

bool DiagnosticCache::NoError() const
{
    for (auto& diag : cachedDiags) {
        if (diag.diagSeverity == DiagSeverity::DS_ERROR) {
            return false;
        }
    }
    return true;
}

DiagnosticCache::DiagCacheKey DiagnosticCache::ExtractKey(const DiagnosticEngine& diag)
{
    if (diag.GetDisableDiagDeep() == 0) {
        return 0;
    } else {
        return 1;
    }
}

void DiagnosticCache::ToExclude(const DiagnosticEngine& diagBefore)
{
    cachedDiags = diagBefore.GetStoredDiags();
}

void DiagnosticCache::BackUp(const DiagnosticEngine& diagAfter)
{
    auto& storedDiags = diagAfter.GetStoredDiags();
    if (storedDiags.size() > cachedDiags.size()) {
        cachedDiags = std::vector<Diagnostic>(
            storedDiags.begin() + static_cast<long>(cachedDiags.size()), storedDiags.end());
    } else {
        cachedDiags.clear();
    }
}

void DiagnosticCache::Restore(DiagnosticEngine& dst)
{
    auto old = dst.ConsumeStoredDiags();
    old.insert(old.end(), cachedDiags.begin(), cachedDiags.end());
    dst.SetStoredDiags(std::move(old));
}
}; // namespace Cangjie
