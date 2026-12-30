// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include <array>
#include <cstring>
#include <csignal>
#include <string>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

#include "gtest/gtest.h"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/MacroMsgFormat_generated.h"
#include "cangjie/Macro/MacroEvalMsgSerializer.h"
#include "cangjie/Basic/Position.h"

using namespace MacroMsgFormat;
using Cangjie::MacroEvalMsgSerializer;
using Cangjie::Position;

namespace {
// Fields of MacroResult that a caller may want to be absent on purpose. Each
// builder below deliberately omits a subset of these to reach a specific
// "field is a legal default (absent)" guard branch in the deserializers.
struct EmptyResult {
    bool withoutTks{true};
    bool withoutItems{true};
    bool withoutAssertParents{true};
    bool withoutDiags{true};
    bool withoutId{true};
    uint8_t status{0};
};

// Build a FlatBuffer (MacroMsgFormat::Position) for serialization payloads.
// NOTE: this is the schema struct, NOT Cangjie::Position - CreateToken /
// CreateIdInfo take const MacroMsgFormat::Position*, so never mix them.
MacroMsgFormat::Position MakePos(uint32_t fileID, int line, int column)
{
    return MacroMsgFormat::Position(fileID, line, column);
}

// MacroResult{id occupied exactly} (identifier + pos), nothing else.
flatbuffers::Offset<IdInfo> BuildIdOffsets(flatbuffers::FlatBufferBuilder& b)
{
    auto name = b.CreateString("M");
    MacroMsgFormat::Position pos(1, 1, 1);
    return CreateIdInfo(b, name, &pos);
}

// A valid FlatBuffer MacroMsg{content=macroResult}, with the fields marked in
// \p ctl left at their (legal) defaults so the Verifier accepts the buffer but
// the corresponding field accessor returns nullptr.
std::vector<uint8_t> BuildMacroResultMsg(const EmptyResult& ctl)
{
    flatbuffers::FlatBufferBuilder b(128);
    flatbuffers::Offset<IdInfo> idOff;
    if (!ctl.withoutId) {
        idOff = BuildIdOffsets(b);
    }
    // All four optional fields are vectors of table offsets; create each only
    // when the control says it should be present.
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<MacroMsgFormat::Token>>> tksOff;
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<MacroMsgFormat::ItemInfo>>> itemsOff;
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<flatbuffers::String>>> parentsOff;
    flatbuffers::Offset<flatbuffers::Vector<flatbuffers::Offset<MacroMsgFormat::Diagnostic>>> diagsOff;
    if (!ctl.withoutTks) {
        tksOff = b.CreateVector(
            std::vector<flatbuffers::Offset<MacroMsgFormat::Token>>{});
    }
    if (!ctl.withoutItems) {
        itemsOff = b.CreateVector(
            std::vector<flatbuffers::Offset<MacroMsgFormat::ItemInfo>>{});
    }
    if (!ctl.withoutAssertParents) {
        parentsOff = b.CreateVector(
            std::vector<flatbuffers::Offset<flatbuffers::String>>{});
    }
    if (!ctl.withoutDiags) {
        diagsOff = b.CreateVector(
            std::vector<flatbuffers::Offset<MacroMsgFormat::Diagnostic>>{});
    }
    auto resOff = CreateMacroResult(b, idOff, ctl.status, tksOff, itemsOff, parentsOff, diagsOff);
    auto msgOff = CreateMacroMsg(b, MsgContent_macroResult, resOff.Union());
    b.Finish(msgOff);
    return std::vector<uint8_t>(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
}

// Build an ItemInfo with the given union payload. \p type selects the union
// branch; the value pointer must match that branch (e.g. a CreateString offset
// for OptionValue_sValue, or a CreateStruct(IntValue) offset for iValue).
flatbuffers::Offset<ItemInfo> BuildItemInfo(flatbuffers::FlatBufferBuilder& b, const char* key,
    OptionValue type, flatbuffers::Offset<void> value)
{
    auto k = b.CreateString(key);
    return CreateItemInfo(b, k, type, value);
}

// A valid MacroResult{id absent}
// (a legal default; needs a test because nullable id() must not be dereferenced).
std::vector<uint8_t> BuildIdAbsentMacroMsg()
{
    return BuildMacroResultMsg(EmptyResult{});
}

// Finish a MacroMsg{content=macroResult} carrying exactly the given ItemInfo
// records, all built on \p b. IMPORTANT: the item offsets must come from the
// SAME builder -- FlatBuffers offsets are builder-relative, so mixing builders
// produces a corrupt payload whose items() accessor reads garbage/crashes.
void FinishMacroResultItemsMsg(flatbuffers::FlatBufferBuilder& b,
    const std::vector<flatbuffers::Offset<ItemInfo>>& items, uint8_t status = 0)
{
    auto idOff = BuildIdOffsets(b);
    auto itemsOff = (items.empty()) ? 0 : b.CreateVector(items);
    auto resOff = CreateMacroResult(b, idOff, status, 0, itemsOff, 0, 0);
    auto msgOff = CreateMacroMsg(b, MsgContent_macroResult, resOff.Union());
    b.Finish(msgOff);
}

// Read the finished buffer off \p b after FinishMacroResultItemsMsg / a k*Finish.
std::vector<uint8_t> GetBuffer(flatbuffers::FlatBufferBuilder& b)
{
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
    return buf;
}

// Truncated (malformed) buffer: the Verifier must reject it.
std::vector<uint8_t> BuildTruncatedMacroMsg()
{
    auto full = BuildIdAbsentMacroMsg();
    full.resize(full.size() / 2);  // cut in half
    return full;
}

// Run fn in a child process; the parent reports whether it was killed by a signal,
// returning (signaled, signo). fork isolation keeps a SIGSEGV (if the fix is ever
// reverted) confined to the child so the gtest process survives and reports failure.
template <typename Fn>
static std::pair<bool, int> RunInChild(Fn fn)
{
    pid_t pid = fork();
    if (pid == 0) {
        // Child: just run the target; _exit on normal return.
        fn();
        _exit(0);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFSIGNALED(status)) {
        return {true, WTERMSIG(status)};
    }
    return {false, 0};
}
}  // namespace

// Guard 1: id-absent attack payload. The fixed version returns safely (no crash),
// leaving id empty.
TEST(LSPDeserGuardTest, MacroResultIdAbsentIsSafe)
{
    auto buf = BuildIdAbsentMacroMsg();
    ASSERT_FALSE(buf.empty());

    // content must be macroResult (sanity-check the payload was built correctly)
    EXPECT_EQ(MacroEvalMsgSerializer::GetMacroMsgContenType(buf),
              MacroMsgFormat::MsgContent_macroResult);

    auto [signaled, signo] = RunInChild([&] {
        std::string id = "UNTOUCHED";
        Cangjie::Position pos;
        // Fixed:  GetVerifiedMacroResult -> id()=nullptr -> Errorln + return, no crash.
        // Reverted: GetMacroMsg->content_as_macroResult()->id()->name() => SIGSEGV.
        MacroEvalMsgSerializer::DeSerializeIdInfoFromResult(id, pos, buf);
    });

    EXPECT_FALSE(signaled) << "DeSerializeIdInfoFromResult crashed on id-absent buffer (signal "
                           << signo << "), the LSP deserialization guard may have been reverted!";
    if (signaled) {
        GTEST_FAIL() << "LSP regression: nullptr dereference on result->id()->name() -> SIGSEGV. "
                     << "Confirm GetVerifiedMacroResult and the per-field null checks are present.";
    }
}

// Guard 2: truncated buffer. The Verifier must reject it without crashing.
TEST(LSPDeserGuardTest, TruncatedBufferIsRejected)
{
    auto buf = BuildTruncatedMacroMsg();

    auto [signaled, signo] = RunInChild([&] {
        std::string id;
        Cangjie::Position pos;
        MacroEvalMsgSerializer::DeSerializeIdInfoFromResult(id, pos, buf);
    });

    EXPECT_FALSE(signaled) << "Truncated buffer crashed (signal " << signo
                           << "), the Verifier did not intercept it!";
}

// Guard 3: assert the Verifier directly. The fixed VerifyMacroMsgBuffer returns
// false for a truncated buffer.
TEST(LSPDeserGuardTest, VerifyMacroMsgBufferRejectsTruncated)
{
    auto buf = BuildTruncatedMacroMsg();
    flatbuffers::Verifier verifier(buf.data(), buf.size(), 128, 2000000);
    EXPECT_FALSE(VerifyMacroMsgBuffer(verifier))
        << "a truncated buffer should be rejected by the Verifier";
}

// Guard 4: the Verifier returns true for a structurally-valid but id-absent buffer
// (an absent field is a legal default). This is exactly why the fix needs the dual
// defence of "Verifier + per-field null check" and cannot rely on the Verifier alone.
TEST(LSPDeserGuardTest, VerifyMacroMsgBufferAcceptsIdAbsentStruct)
{
    auto buf = BuildIdAbsentMacroMsg();
    flatbuffers::Verifier verifier(buf.data(), buf.size(), 128, 2000000);
    EXPECT_TRUE(VerifyMacroMsgBuffer(verifier))
        << "id-absent is structurally valid; the Verifier lets it through -- the field "
        << "null check is required to back it up";
}

// ---------------------------------------------------------------------------
// P1: absent-field guard coverage for the DeSerialize*FromResult family.
// Each case feeds a structurally-valid MacroMsg buffer (the Verifier passes)
// that is deliberately missing the field the deserializer reads, and asserts
// the deserializer returns without crashing and leaves the out-param in the
// state you would expect from the "field absent" early-return branch.
// ---------------------------------------------------------------------------

// Result with neither tks nor diags nor items nor assertParents nor id:
// every DeSerialize*FromResult helper must survive the GetVerifiedMacroResult
// nullptr early-return (the buffer is valid but the union content is absent).
TEST(LSPDeserGuardTest, DeserializeAllFromResultWithEmptyResult)
{
    auto buf = BuildMacroResultMsg(EmptyResult{});

    std::vector<Cangjie::Token> tks(1, Cangjie::Token(Cangjie::TokenKind::IDENTIFIER, "pre"));
    MacroEvalMsgSerializer::DeSerializeTksFromResult(tks, buf); // 540-541
    EXPECT_TRUE(tks.empty());                                   // tks cleared first

    std::vector<Cangjie::Diagnostic> diags(1, Cangjie::Diagnostic());
    MacroEvalMsgSerializer::DeSerializeDiagsFromResult(diags, buf); // 555-556
    EXPECT_TRUE(diags.empty());

    std::vector<Cangjie::ItemInfo> items(1);
    MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf); // 579-580
    EXPECT_TRUE(items.empty());

    std::vector<std::string> assertParents(1, "pre");
    MacroEvalMsgSerializer::DeSerializeAssertParentsFromResult(assertParents, buf); // 594-595
    EXPECT_TRUE(assertParents.empty());
}

// Each field individually present as an *empty* vector: the field accessor is
// non-null, so the deserializers go past the nullptr guard and clear again.
TEST(LSPDeserGuardTest, DeserializeFromResultWithPresentEmptyFields)
{
    auto buf = BuildMacroResultMsg(EmptyResult{ .withoutTks = false, .withoutItems = false,
                                               .withoutAssertParents = false, .withoutDiags = false,
                                               .withoutId = false });

    std::vector<Cangjie::Token> tks(1, Cangjie::Token(Cangjie::TokenKind::IDENTIFIER, "pre"));
    MacroEvalMsgSerializer::DeSerializeTksFromResult(tks, buf);
    EXPECT_TRUE(tks.empty());

    std::vector<Cangjie::Diagnostic> diags(1, Cangjie::Diagnostic());
    MacroEvalMsgSerializer::DeSerializeDiagsFromResult(diags, buf);
    EXPECT_TRUE(diags.empty());

    std::vector<std::string> assertParents(1, "pre");
    MacroEvalMsgSerializer::DeSerializeAssertParentsFromResult(assertParents, buf);
    EXPECT_TRUE(assertParents.empty());
}

// The absent-item path of DeserializeItemsFromItemsBuf: a structurally-valid
// result whose first item has no key (key() == nullptr). The Verifier accepts
// it -- an absent string field is a legal default -- and the deserializer must
// skip that item instead of dereferencing the absent key (-> SIGSEGV) or
// leaving a half-initialized ItemInfo with kind == 0 behind.
// Positive check: the invalid item is dropped and the valid item decodes.
TEST(LSPDeserGuardTest, DeserializeItemsFromResultSkipsKeyAbsentItem)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto skipItem = CreateItemInfo(b, 0, OptionValue_sValue,
        b.CreateString("will-be-skipped").Union()); // key intentionally omitted
    auto okItem = CreateItemInfo(b, b.CreateString("k2"), OptionValue_sValue,
        b.CreateString("v2").Union());
    FinishMacroResultItemsMsg(b,
        std::vector<flatbuffers::Offset<ItemInfo>>{skipItem, okItem});
    auto buf = GetBuffer(b);

    auto [signaled, signo] = RunInChild([&] {
        std::vector<Cangjie::ItemInfo> items;
        MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);
        _exit((items.size() == 1u && items[0].key == "k2" && items[0].sValue == "v2")
                  ? 0
                  : 1);
    });
    EXPECT_FALSE(signaled) << "DeSerializeItemsFromResult SEGV on key-absent item (signal "
                           << signo << "): the key() null guard may have been reverted!";

    // Re-run in-process for a precise diagnostic (no fork noise).
    std::vector<Cangjie::ItemInfo> items;
    MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);
    ASSERT_EQ(items.size(), 1u) << "invalid item must not occupy a slot";
    EXPECT_EQ(items[0].key, "k2");
    EXPECT_EQ(items[0].sValue, "v2");
}

// A MacroResult carrying all four ItemKind value types round-trips through
// DeSerializeItemsFromResult (ItemKind enum -> union selector -> ItemKind back),
// covering the ItemInfo switch in the items deserializer.
TEST(LSPDeserGuardTest, DeserializeItemsFromResultAllKindsRoundtrip)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto sVal = b.CreateString("sv");
    auto strItem = BuildItemInfo(b, "s", OptionValue_sValue, sVal.Union());
    auto iItem = BuildItemInfo(b, "i", OptionValue_iValue,
        b.CreateStruct(MacroMsgFormat::IntValue(42)).Union());
    auto boItem = BuildItemInfo(b, "bo", OptionValue_bValue,
        b.CreateStruct(MacroMsgFormat::BoolValue(true)).Union());
    // Build a REAL Token vector (val field present) so the TKS branch decodes
    // normally. A val-absent TokensValue is covered separately by the guard test
    // DeserializeItemsFromResultSurvivesAbsentVal below.
    auto emptyTks = CreateTokensValue(b,
        b.CreateVector(std::vector<flatbuffers::Offset<MacroMsgFormat::Token>>{}));
    auto tItem = BuildItemInfo(b, "t", OptionValue_tValue, emptyTks.Union());
    FinishMacroResultItemsMsg(b,
        std::vector<flatbuffers::Offset<ItemInfo>>{strItem, iItem, boItem, tItem});
    auto buf = GetBuffer(b);

    std::vector<Cangjie::ItemInfo> items;
    MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);

    ASSERT_EQ(items.size(), 4u);
    EXPECT_EQ(items[0].kind, Cangjie::ItemKind::STRING);
    EXPECT_EQ(items[0].sValue, "sv");
    EXPECT_EQ(items[1].kind, Cangjie::ItemKind::INT);
    EXPECT_EQ(items[1].iValue, 42);
    EXPECT_EQ(items[2].kind, Cangjie::ItemKind::BOOL);
    EXPECT_EQ(items[2].bValue, true);
    EXPECT_EQ(items[3].kind, Cangjie::ItemKind::TKS);
    EXPECT_TRUE(items[3].tValue.empty());
}

// The ItemKind::TKS item also decodes its embedded token vector: two tokens,
// each with delimiterNum and begin/end positions preserved.
TEST(LSPDeserGuardTest, DeserializeItemsFromResultDecodesTksItem)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto beginPos = MakePos(1, 2, 3);
    auto endPos = MakePos(1, 2, 5);
    auto tOff = CreateToken(b, static_cast<uint8_t>(Cangjie::TokenKind::INTEGER_LITERAL),
        b.CreateString("17"), &beginPos, &endPos, 4);
    auto tokensOff = CreateTokensValue(b,
        b.CreateVector(std::vector<flatbuffers::Offset<MacroMsgFormat::Token>>{tOff}));
    auto tItem = BuildItemInfo(b, "t", OptionValue_tValue, tokensOff.Union());
    FinishMacroResultItemsMsg(b, std::vector<flatbuffers::Offset<ItemInfo>>{tItem});
    auto buf = GetBuffer(b);

    std::vector<Cangjie::ItemInfo> items;
    MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);

    ASSERT_EQ(items.size(), 1u);
    ASSERT_EQ(items[0].tValue.size(), 1u);
    EXPECT_EQ(items[0].tValue[0].Value(), "17");
    EXPECT_EQ(items[0].tValue[0].kind, Cangjie::TokenKind::INTEGER_LITERAL);
    EXPECT_EQ(items[0].tValue[0].delimiterNum, 4u);
    EXPECT_EQ(items[0].tValue[0].Begin().fileID, 1u);
    EXPECT_EQ(items[0].tValue[0].Begin().line, 2);
    EXPECT_EQ(items[0].tValue[0].Begin().column, 3);
}

// Result-direction guard: a TokensValue whose val() is absent must be skipped
// without crashing and without leaving a half-valid ItemInfo behind, while a
// later valid item still decodes.
TEST(LSPDeserGuardTest, DeserializeItemsFromResultSurvivesAbsentVal)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto tNoVal = BuildItemInfo(b, "tNoVal", OptionValue_tValue, CreateTokensValue(b, 0).Union());
    auto ok = BuildItemInfo(b, "ok", OptionValue_sValue, b.CreateString("v").Union());
    FinishMacroResultItemsMsg(b, std::vector<flatbuffers::Offset<ItemInfo>>{tNoVal, ok});
    auto buf = GetBuffer(b);

    auto [signaled, signo] = RunInChild([&] {
        std::vector<Cangjie::ItemInfo> items;
        MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);
        _exit((items.size() == 1u && items[0].key == "ok" && items[0].sValue == "v") ? 0 : 1);
    });
    EXPECT_FALSE(signaled) << "DeSerializeItemsFromResult SEGV on absent val (signal " << signo
                           << "): the val() null guard may have been reverted!";

    std::vector<Cangjie::ItemInfo> items;
    MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].key, "ok");
    EXPECT_EQ(items[0].sValue, "v");
}

// Result-direction guard: a key-present item whose sValue union payload is
// absent (value_as_sValue() == nullptr) must also be dropped rather than
// occupying a slot with kind == 0.
TEST(LSPDeserGuardTest, DeserializeItemsFromResultSkipsAbsentSValue)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto noValue = CreateItemInfo(b, b.CreateString("noValue"), OptionValue_sValue, 0);
    auto ok = BuildItemInfo(b, "ok", OptionValue_sValue, b.CreateString("v").Union());
    FinishMacroResultItemsMsg(b, std::vector<flatbuffers::Offset<ItemInfo>>{noValue, ok});
    auto buf = GetBuffer(b);

    std::vector<Cangjie::ItemInfo> items;
    MacroEvalMsgSerializer::DeSerializeItemsFromResult(items, buf);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].key, "ok");
    EXPECT_EQ(items[0].sValue, "v");
}

// Result-direction guard: a structurally-valid Diagnostic with every optional
// field absent must deserialize with default values instead of dereferencing
// absent begin/end/errorMessage/mainHint accessors.
TEST(LSPDeserGuardTest, DeserializeDiagsFromResultSurvivesAbsentFields)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto diagOff = CreateDiagnostic(b);
    auto diagsOff = b.CreateVector(std::vector<flatbuffers::Offset<Diagnostic>>{diagOff});
    auto resOff = CreateMacroResult(b, 0, 0, 0, 0, 0, diagsOff);
    auto msgOff = CreateMacroMsg(b, MsgContent_macroResult, resOff.Union());
    b.Finish(msgOff);
    auto buf = GetBuffer(b);

    auto [signaled, signo] = RunInChild([&] {
        std::vector<Cangjie::Diagnostic> diags;
        MacroEvalMsgSerializer::DeSerializeDiagsFromResult(diags, buf);
        _exit((diags.size() == 1u && diags[0].errorMessage.empty() &&
               diags[0].mainHint.str.empty())
                  ? 0
                  : 1);
    });
    EXPECT_FALSE(signaled) << "DeSerializeDiagsFromResult SEGV on absent diag fields (signal "
                           << signo << "): the diag field null guards may have been reverted!";

    std::vector<Cangjie::Diagnostic> diags;
    MacroEvalMsgSerializer::DeSerializeDiagsFromResult(diags, buf);
    ASSERT_EQ(diags.size(), 1u);
    EXPECT_EQ(diags[0].errorMessage, "");
    EXPECT_EQ(diags[0].mainHint.str, "");
}

// A status value that does not map to a valid MacroEvalStatus enumerator.
// The deserializer does a raw static_cast from the wire byte; the contract is
// that the result is read back bit-for-bit (e.g. a debug build may mask it).
TEST(LSPDeserGuardTest, DeSerializeStatusFromResultReadsRawByte)
{
    auto buf = BuildMacroResultMsg(EmptyResult{ .withoutId = false, .status = 0xFF });
    auto status = MacroEvalMsgSerializer::DeSerializeStatusFromResult(buf);
    EXPECT_EQ(static_cast<uint8_t>(status), 0xFF);
}

// A result whose id.name is absent -> "id.name is absent" guard (not a crash).
TEST(LSPDeserGuardTest, DeSerializeIdInfoFromResultNameAbsent)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto idNoNamePos = MakePos(1, 1, 1);
    auto idNoName = CreateIdInfo(b, 0, &idNoNamePos); // name omitted
    auto resOff = CreateMacroResult(b, idNoName, 0, 0, 0, 0, 0);
    auto msgOff = CreateMacroMsg(b, MsgContent_macroResult, resOff.Union());
    b.Finish(msgOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());

    std::string id = "UNTOUCHED";
    Cangjie::Position pos;
    MacroEvalMsgSerializer::DeSerializeIdInfoFromResult(id, pos, buf);
    EXPECT_EQ(id, "UNTOUCHED"); // early-return left it alone
}

// A result whose id.pos is absent -> "id.pos is absent" guard.
TEST(LSPDeserGuardTest, DeSerializeIdInfoFromResultPosAbsent)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto idNoPos = CreateIdInfo(b, b.CreateString("M"), nullptr); // pos omitted
    auto resOff = CreateMacroResult(b, idNoPos, 0, 0, 0, 0, 0);
    auto msgOff = CreateMacroMsg(b, MsgContent_macroResult, resOff.Union());
    b.Finish(msgOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());

    std::string id = "UNTOUCHED";
    Cangjie::Position pos;
    MacroEvalMsgSerializer::DeSerializeIdInfoFromResult(id, pos, buf);
    EXPECT_EQ(id, "UNTOUCHED");
}

// A MacroResult carrying a non-empty assertParents list decodes the strings
// (and the assertParents() null guard above it is skipped for a valid buffer).
TEST(LSPDeserGuardTest, DeSerializeAssertParentsFromResultDecodesList)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto idOff = BuildIdOffsets(b);
    std::vector<flatbuffers::Offset<flatbuffers::String>> names;
    names.push_back(b.CreateString("parent.m1"));
    names.push_back(b.CreateString("parent.m2"));
    auto resOff = CreateMacroResult(b, idOff, 0, 0, 0, b.CreateVector(names), 0);
    auto msgOff = CreateMacroMsg(b, MsgContent_macroResult, resOff.Union());
    b.Finish(msgOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());

    std::vector<std::string> assertParents;
    MacroEvalMsgSerializer::DeSerializeAssertParentsFromResult(assertParents, buf);

    ASSERT_EQ(assertParents.size(), 2u);
    EXPECT_EQ(assertParents[0], "parent.m1");
    EXPECT_EQ(assertParents[1], "parent.m2");
}

// ---------------------------------------------------------------------------
// Call-direction (srv) absent-field guard coverage for the DeSerialize*FromCall
// family and the shared token decoder. A MacroCall table is a set of optional
// fields, so a buffer that passes the Verifier may legally omit any of them;
// the srv consumer must survive the absent-field accessors (nullptr) instead
// of dereferencing them and crashing the macro server process.
// ---------------------------------------------------------------------------

// Finish a bare MacroCall table (all fields at their defaults) as the buffer
// root and hand the deserializers the same table reference the srv code passes
// in after verifying the wrapping MacroMsg.
static std::vector<uint8_t> BuildBareMacroCallBuf()
{
    flatbuffers::FlatBufferBuilder b(128);
    auto callOff = CreateMacroCall(b);
    b.Finish(callOff);
    return std::vector<uint8_t>(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
}

// Bare MacroCall: every optional field is absent. Reverted guards SIGSEGV on
// id()->name(), *args(), *attrs(), parentNames()->size(), childMsges()->size()
// and *begin()/*end(); the fixed versions return with the out-params cleared.
TEST(LSPDeserGuardTest, FromCallFamilySurvivesBareMacroCall)
{
    auto buf = BuildBareMacroCallBuf();
    auto& callFmt = *flatbuffers::GetRoot<MacroMsgFormat::MacroCall>(buf.data());

    auto [signaled, signo] = RunInChild([&] {
        std::string id = "UNTOUCHED";
        Cangjie::Position pos;
        MacroEvalMsgSerializer::DeSerializeIdInfoFromCall(id, pos, callFmt);
        std::vector<Cangjie::Token> args(1, Cangjie::Token(Cangjie::TokenKind::IDENTIFIER, "pre"));
        MacroEvalMsgSerializer::DeSerializeArgsFromCall(args, callFmt);
        std::vector<Cangjie::Token> attrs(1, Cangjie::Token(Cangjie::TokenKind::IDENTIFIER, "pre"));
        MacroEvalMsgSerializer::DeSerializeAttrsFromCall(attrs, callFmt);
        std::vector<std::string> parentNames(1, "pre");
        MacroEvalMsgSerializer::DeSerializeParentNamesFromCall(parentNames, callFmt);
        std::vector<Cangjie::ChildMessage> childMsges(1);
        MacroEvalMsgSerializer::DeSerializeChildMsgesFromCall(childMsges, callFmt);
        Cangjie::Position begin;
        Cangjie::Position end;
        MacroEvalMsgSerializer::DeSerializeRangeFromCall(begin, end, callFmt);
    });
    EXPECT_FALSE(signaled) << "DeSerialize*FromCall crashed on a bare MacroCall (signal " << signo
                           << "), the call-direction absent-field guard may have been reverted!";
    if (signaled) {
        GTEST_FAIL() << "LSP regression: nullptr dereference in the srv->macro direction -> SIGSEGV.";
    }

    // Re-run in-process for precise value assertions (safe once not signaled).
    std::string id = "UNTOUCHED";
    Cangjie::Position pos;
    MacroEvalMsgSerializer::DeSerializeIdInfoFromCall(id, pos, callFmt);
    EXPECT_EQ(id, "UNTOUCHED"); // id absent -> early-return leaves it alone

    std::vector<Cangjie::Token> args(1, Cangjie::Token(Cangjie::TokenKind::IDENTIFIER, "pre"));
    MacroEvalMsgSerializer::DeSerializeArgsFromCall(args, callFmt);
    EXPECT_TRUE(args.empty()); // cleared first, then the absent-field guard returns

    std::vector<Cangjie::Token> attrs(1, Cangjie::Token(Cangjie::TokenKind::IDENTIFIER, "pre"));
    MacroEvalMsgSerializer::DeSerializeAttrsFromCall(attrs, callFmt);
    EXPECT_TRUE(attrs.empty());

    std::vector<std::string> parentNames(1, "pre");
    MacroEvalMsgSerializer::DeSerializeParentNamesFromCall(parentNames, callFmt);
    EXPECT_TRUE(parentNames.empty());

    std::vector<Cangjie::ChildMessage> childMsges(1);
    MacroEvalMsgSerializer::DeSerializeChildMsgesFromCall(childMsges, callFmt);
    EXPECT_TRUE(childMsges.empty());
}

// A MacroCall with id present but name/pos absent must not crash; the out
// params keep their prior values like the result-direction id guards.
TEST(LSPDeserGuardTest, FromCallIdNameAbsentLeavesIdUntouched)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto idNoName = CreateIdInfo(b, 0, nullptr); // name and pos omitted
    auto callOff = CreateMacroCall(b, idNoName);
    b.Finish(callOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
    auto& callFmt = *flatbuffers::GetRoot<MacroMsgFormat::MacroCall>(buf.data());

    auto [signaled, signo] = RunInChild([&] {
        std::string id = "UNTOUCHED";
        Cangjie::Position pos;
        MacroEvalMsgSerializer::DeSerializeIdInfoFromCall(id, pos, callFmt);
    });
    EXPECT_FALSE(signaled) << "DeSerializeIdInfoFromCall crashed on id.name-absent buffer (signal "
                           << signo << ")!";
    if (signaled) {
        GTEST_FAIL() << "LSP regression: nullptr dereference on call->id()->name() -> SIGSEGV.";
    }

    std::string id = "UNTOUCHED";
    Cangjie::Position pos;
    MacroEvalMsgSerializer::DeSerializeIdInfoFromCall(id, pos, callFmt);
    EXPECT_EQ(id, "UNTOUCHED");
}

// A MacroCall whose args vector holds a token with value/begin/end absent:
// the shared token decoder falls back to defaults instead of dereferencing
// nullptr, and the args vector still decodes to one default-valued token.
TEST(LSPDeserGuardTest, FromCallArgsTokenWithAbsentFieldsIsSafe)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto tkOff = CreateToken(b, static_cast<uint8_t>(Cangjie::TokenKind::IDENTIFIER),
        0, nullptr, nullptr, 0); // value/begin/end omitted
    auto argsOff = b.CreateVector(std::vector<flatbuffers::Offset<MacroMsgFormat::Token>>{tkOff});
    auto callOff = CreateMacroCall(b, 0, false, argsOff);
    b.Finish(callOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
    auto& callFmt = *flatbuffers::GetRoot<MacroMsgFormat::MacroCall>(buf.data());

    auto [signaled, signo] = RunInChild([&] {
        std::vector<Cangjie::Token> args;
        MacroEvalMsgSerializer::DeSerializeArgsFromCall(args, callFmt);
    });
    EXPECT_FALSE(signaled) << "DeserializeTokenFromTokenBuf crashed on a token with absent "
                           << "value/begin/end (signal " << signo << ")!";
    if (signaled) {
        GTEST_FAIL() << "LSP regression: nullptr dereference on tkBuffer.value()->str() -> SIGSEGV.";
    }

    std::vector<Cangjie::Token> args;
    MacroEvalMsgSerializer::DeSerializeArgsFromCall(args, callFmt);
    ASSERT_EQ(args.size(), 1u);
    EXPECT_EQ(args[0].Value(), "");
}

// A MacroCall whose childMsges element omits childName and items: the
// invalid entry is dropped (aligned with the items drop guard), no empty
// placeholder with childName="" is left behind.
TEST(LSPDeserGuardTest, FromCallChildMsgWithAbsentFieldsIsSafe)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto childOff = CreateChildMsg(b); // childName/items omitted
    auto childrenOff =
        b.CreateVector(std::vector<flatbuffers::Offset<MacroMsgFormat::ChildMsg>>{childOff});
    auto callOff = CreateMacroCall(b, 0, false, 0, 0, 0, childrenOff);
    b.Finish(callOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
    auto& callFmt = *flatbuffers::GetRoot<MacroMsgFormat::MacroCall>(buf.data());

    auto [signaled, signo] = RunInChild([&] {
        std::vector<Cangjie::ChildMessage> childMsges;
        MacroEvalMsgSerializer::DeSerializeChildMsgesFromCall(childMsges, callFmt);
    });
    EXPECT_FALSE(signaled) << "DeSerializeChildMsgesFromCall crashed on a ChildMsg with absent "
                           << "childName/items (signal " << signo << ")!";
    if (signaled) {
        GTEST_FAIL() << "LSP regression: nullptr dereference on childMsg->childName()->str() -> SIGSEGV.";
    }

    std::vector<Cangjie::ChildMessage> childMsges;
    MacroEvalMsgSerializer::DeSerializeChildMsgesFromCall(childMsges, callFmt);
    ASSERT_EQ(childMsges.size(), 0u);
}

// Call-direction guard: invalid ItemInfo entries (absent key or absent union
// payload) inside a ChildMsg must be dropped so TraverseMacroNode never builds
// truncated (key, type, value) triples for the runtime.
TEST(LSPDeserGuardTest, FromCallChildMsgSkipsInvalidItems)
{
    flatbuffers::FlatBufferBuilder b(128);
    auto noKey = CreateItemInfo(b, 0, OptionValue_sValue, b.CreateString("v").Union());
    auto noValue = CreateItemInfo(b, b.CreateString("noValue"), OptionValue_sValue, 0);
    auto ok = BuildItemInfo(b, "ok", OptionValue_iValue,
        b.CreateStruct(MacroMsgFormat::IntValue(7)).Union());
    auto itemsOff = b.CreateVector(
        std::vector<flatbuffers::Offset<ItemInfo>>{noKey, noValue, ok});
    auto childOff = CreateChildMsg(b, b.CreateString("inner"), itemsOff);
    auto childrenOff =
        b.CreateVector(std::vector<flatbuffers::Offset<MacroMsgFormat::ChildMsg>>{childOff});
    auto callOff = CreateMacroCall(b, 0, false, 0, 0, 0, childrenOff);
    b.Finish(callOff);
    std::vector<uint8_t> buf(b.GetBufferPointer(), b.GetBufferPointer() + b.GetSize());
    auto& callFmt = *flatbuffers::GetRoot<MacroMsgFormat::MacroCall>(buf.data());

    std::vector<Cangjie::ChildMessage> childMsges;
    MacroEvalMsgSerializer::DeSerializeChildMsgesFromCall(childMsges, callFmt);
    ASSERT_EQ(childMsges.size(), 1u);
    EXPECT_EQ(childMsges[0].childName, "inner");
    ASSERT_EQ(childMsges[0].items.size(), 1u);
    EXPECT_EQ(childMsges[0].items[0].key, "ok");
    EXPECT_EQ(childMsges[0].items[0].kind, Cangjie::ItemKind::INT);
    EXPECT_EQ(childMsges[0].items[0].iValue, 7);
}
