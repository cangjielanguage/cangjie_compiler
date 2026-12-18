// Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

/**
 * @file
 *
 * This file implements the StringConvertor.
 */

#include "cangjie/Basic/StringConvertor.h"
#include "cangjie/Lex/Lexer.h"
#include "cangjie/Utils/Unicode.h"

#ifdef _WIN32
#include <limits>
#include <wchar.h>
#include <windows.h>
#endif

using namespace Cangjie;

namespace {
constexpr uint32_t REPLACEMENT_CHAR = 0xFFFD;

#ifdef _WIN32
std::optional<std::wstring> CodePageToUTF16(unsigned codepage, const std::string& original)
{
    std::wstring utf16;
    if (!original.empty()) {
        auto originalSize = static_cast<int>(original.size());
        int len = MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, original.data(), originalSize, nullptr, 0);
        if (len <= 0) {
            return {};
        }
        auto utf16Size = static_cast<std::wstring::size_type>(len);
        utf16.reserve(utf16Size + 1);
        utf16.resize(utf16Size);
        len = MultiByteToWideChar(codepage, MB_ERR_INVALID_CHARS, original.data(), originalSize, utf16.data(),
            static_cast<int>(utf16.size()));
        if (len <= 0) {
            return {};
        }
    }
    return utf16;
}

std::optional<std::string> UTF16ToCodePage(unsigned codepage, std::wstring& utf16)
{
    std::string converted;
    if (!utf16.empty()) {
        auto utf16Size = static_cast<int>(utf16.size());
        int len = WideCharToMultiByte(codepage, 0, utf16.data(), utf16Size, nullptr, 0, nullptr, nullptr);
        if (len <= 0) {
            return {};
        }
        auto convertedSize = static_cast<std::string::size_type>(len);
        converted.reserve(convertedSize + 1);
        converted.resize(convertedSize);
        len = WideCharToMultiByte(codepage, 0, utf16.data(), utf16Size, converted.data(),
            static_cast<int>(converted.size()), nullptr, nullptr);
        if (len <= 0) {
            return {};
        }
    }
    return converted;
}

/*
 * Returns the number of bits before the first 0 bit in the first eight bits of the first byte.
 * The number is also the number of bytes used by the character.
 * 110X_XXXX 10XX_XXXX
 * 1110_XXXX 10XX_XXXX 10XX_XXXX
 * 1111_0XXX 10XX_XXXX 10XX_XXXX 10XX_XXXX
 * 1111_10XX 10XX_XXXX 10XX_XXXX 10XX_XXXX 10XX_XXXX
 * 1111_110X 10XX_XXXX 10XX_XXXX 10XX_XXXX 10XX_XXXX 10XX_XXXX
 */
size_t PreNum(unsigned char byte)
{
    unsigned char mask = 0x80;
    size_t num = 0;
    for (int i = 0; i < 8; i++) { // A byte has 8 bits.
        if ((byte & mask) == mask) {
            mask = mask >> 1;
            num++;
        } else {
            break;
        }
    }
    return num;
}

bool IsGBK(const std::string& data)
{
    size_t i = 0;
    while (i < data.size()) {
        unsigned char dataI = static_cast<unsigned char>(data[i]);
        if (dataI <= 0x7f) {
            // The code must be less than or equal to 127. The code contains only one byte and is compatible with ASCII.
            i++;
            continue;
        }
        // If the value is greater than 127, double-byte encoding is used.
        if (i + 1 >= data.size()) {
            // Not enough bytes
            return false;
        }
        unsigned char dataII = static_cast<unsigned char>(data[i + 1]);
        if (dataI >= 0x81 && dataI <= 0xfe && dataII >= 0x40 && dataII <= 0xfe && dataII != 0x7f) {
            i += 2; // A character contains 2 bytes.
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool IsUTF8(const std::string& data)
{
    size_t i = 0;
    const size_t MIN_PRENUM = 3;
    while (i < data.size()) {
        if ((data[i] & 0x80) == 0x00) {
            // 0XXX_XXXX for ASCII
            i++;
            continue;
        }
        size_t num = PreNum(static_cast<unsigned char>(data[i]));
        if (num < MIN_PRENUM) {
            // In UTF-8 encoding, multiple bytes must contain at least 2 bytes,
            // the min number of bytes used by the character is 3.
            // In other cases, the utf-8 is not used.
            return false;
        }
        i++;
        for (size_t j = 1; j < num; j++) {
            // Check whether the following num - 1 byte is 10 open.
            if (i >= data.size()) {
                // Not enough bytes
                return false;
            }
            if ((data[i] & 0xc0) != 0x80) {
                return false;
            }
            i++;
        }
    }
    return true;
}
#endif
} // namespace

std::string StringConvertor::GetUnicodeAndToUTF8(
    std::string::const_iterator& it, const std::string::const_iterator& strEnd)
{
    static const std::unordered_map<char, uint32_t> hexadecimalMap = {{'0', 0}, {'1', 1}, {'2', 2}, {'3', 3}, {'4', 4},
        {'5', 5}, {'6', 6}, {'7', 7}, {'8', 8}, {'9', 9}, {'A', 10}, {'B', 11}, {'C', 12}, {'D', 13}, {'E', 14},
        {'F', 15}, {'a', 10}, {'b', 11}, {'c', 12}, {'d', 13}, {'e', 14}, {'f', 15}};
    constexpr uint32_t base = 16;
    const auto begin = it;
    uint32_t unicodePoint = 0;
    while (it != strEnd) {
        const auto digit = hexadecimalMap.find(*it);
        if (digit == hexadecimalMap.end()) {
            break;
        }
        if (it - begin < UNICODE_MAX_NUM) {
            unicodePoint = unicodePoint * base + digit->second;
        }
        ++it;
    }
    if (it == begin || it - begin > UNICODE_MAX_NUM) {
        return {};
    }
    return CodepointToUTF8(unicodePoint);
}

/**
 * Normalize function is used to deal with escape characters and convert raw string into string which can be processed
 * in codegen directly.
 */
std::string StringConvertor::Normalize(const std::string& str, bool isRawString)
{
    std::unordered_map<char, char> escapeList{{'0', '\0'}, {'\\', '\\'}, {'b', '\b'}, {'f', '\f'}, {'n', '\n'},
        {'r', '\r'}, {'t', '\t'}, {'v', '\v'}, {'\'', '\''}, {'\"', '\"'}, {'\?', '\?'}};
    std::string str1{};
    str1.reserve(str.size());
    for (auto it = str.begin(); it != str.cend(); ++it) {
        if (*it == '\\' && (it + 1) != str.cend() && !isRawString) {
            // it + 1 mast 'u' and  it + 2 mast '{'
            if ((it + 2) != str.cend() && *(it + 1) == 'u' && *(it + 2) == '{') {
                // "\u{" need add 3
                it += 3;
                auto value = GetUnicodeAndToUTF8(it, str.cend());
                if (it == str.cend() || *it != '}') {
                    str1 += CodepointToUTF8(REPLACEMENT_CHAR);
                    --it; // Leave the first non-hex character for the next iteration.
                } else {
                    str1 += value.empty() ? CodepointToUTF8(REPLACEMENT_CHAR) : value;
                }
            } else if (auto escapedChar = escapeList.find(*(it + 1)); escapedChar != escapeList.end()) {
                ++it;
                str1 += escapedChar->second;
            }
            if (it == str.cend()) {
                break;
            }
        } else if (*it == '\r') {
            // normalize \r\n to \n in Multiline String
            if ((it + 1) != str.cend() && *(it + 1) == '\n') {
                ++it;
                str1 += *it;
            } else {
                str1 += "\n";
            }
        } else {
            str1 += *it;
        }
    }
    return str1;
}

std::string StringConvertor::CodepointToUTF8(const uint32_t pointValue)
{
    char buffer[Unicode::UNI_MAX_UTF8_BYTES_PER_CODE_POINT];
    auto end = buffer;
    if (!Unicode::IsLegalUnicode(pointValue) || !Unicode::ConvertCodepointToUTF8(pointValue, end)) {
        return {};
    }
    return std::string(buffer, end);
}

namespace {
std::string EscapeString(const std::string& str, const std::unordered_map<char, char>& escapeList)
{
    std::string newStr{};
    newStr.reserve(str.size() + 1);
    auto got = escapeList.end();
    for (char it : str) {
        got = escapeList.find(it);
        if (got != escapeList.end()) {
            newStr += '\\';
            newStr += got->second;
        } else {
            newStr += it;
        }
    }
    return newStr;
}
} // namespace end

std::string StringConvertor::Recover(const std::string& str)
{
    static const std::unordered_map<char, char> ESCAPE_LIST{{'\b', 'b'}, {'\f', 'f'}, {'\n', 'n'}, {'\r', 'r'},
        {'\t', 't'}, {'\v', 'v'}, {'\\', '\\'}, {'\"', '"'}, {'\'', '\''}, {'\0', '0'}};
    return EscapeString(str, ESCAPE_LIST);
}

std::string StringConvertor::RecoverForArkTSSource(const std::string& str)
{
    static const std::unordered_map<char, char> ESCAPE_LIST{{'\b', 'b'}, {'\f', 'f'}, {'\n', 'n'}, {'\r', 'r'},
        {'\t', 't'}, {'\v', 'v'}, {'\\', '\\'}, {'\"', '"'}, {'\'', '\''}, {'\0', '0'}, {'$', '$'}};
    return EscapeString(str, ESCAPE_LIST);
}

std::string StringConvertor::EscapeToJsonString(const std::string& str)
{
    static const std::unordered_map<char, char> ESCAPE_LIST{
        {'\b', 'b'}, {'\f', 'f'}, {'\n', 'n'}, {'\r', 'r'}, {'\t', 't'}, {'\\', '\\'}, {'\"', '"'}};
    return EscapeString(str, ESCAPE_LIST);
}

std::vector<uint32_t> StringConvertor::UTF8ToCodepoint(const std::string& str)
{
    if (str.empty()) {
        return {};
    }
    const auto end = reinterpret_cast<const Unicode::UTF8*>(str.data() + str.size());
    auto source = reinterpret_cast<const Unicode::UTF8*>(str.data());
    std::vector<uint32_t> result(str.size());
    auto target = result.data();
    const auto targetEnd = target + result.size();
    while (source < end) {
        if (Unicode::ConvertUTF8toUTF32(&source, end, &target, targetEnd) != Unicode::ConversionResult::OK) {
            // Strict conversion stops at the invalid byte. Keep valid text on either side during error recovery.
            *target++ = REPLACEMENT_CHAR;
            ++source;
        }
    }
    result.resize(static_cast<size_t>(target - result.data()));
    return result;
}

#ifdef _WIN32

StringConvertor::StrEncoding StringConvertor::GetStringEncoding(const std::string& data)
{
    // IsGBK() is implemented by whether the double bytes fall within the encoding range of gbk,
    // while each byte in the UTF-8 encoding format falls within the encoding range of gbk.
    // Therefore, it is meaningful to call IsUTF8() first to determine whether the encoding is not UTF-8, and then to
    // call IsGBK().
    if (IsUTF8(data)) {
        return StrEncoding::UTF8;
    } else if (IsGBK(data)) {
        return StrEncoding::GBK;
    } else {
        return StrEncoding::UNKNOWN;
    }
}

std::optional<std::string> StringConvertor::GBKToUTF8(const std::string& gbkStr)
{
    std::optional<std::wstring> utf16 = CodePageToUTF16(CP_ACP, gbkStr);
    if (!utf16.has_value()) {
        return {};
    }
    std::optional<std::string> utf8 = UTF16ToCodePage(CP_UTF8, utf16.value());
    return utf8;
}

std::optional<std::string> StringConvertor::UTF8ToGBK(const std::string& utf8Str)
{
    std::optional<std::wstring> utf16 = CodePageToUTF16(CP_UTF8, utf8Str);
    if (!utf16.has_value()) {
        return {};
    }
    // Code Page 936 is the identifier for the GBK encoding in the Windows operating system.
    const static unsigned gbkCode = 936;
    std::optional<std::string> gbk = UTF16ToCodePage(gbkCode, utf16.value());
    return gbk;
}

std::optional<std::string> StringConvertor::NormalizeStringToUTF8(const std::string& data)
{
    StrEncoding encoding = GetStringEncoding(data);
    if (encoding == UTF8) {
        return data;
    } else if (encoding == GBK) {
        return GBKToUTF8(data);
    } else {
        return {};
    }
}

std::optional<std::string> StringConvertor::NormalizeStringToGBK(const std::string& data)
{
    StrEncoding encoding = GetStringEncoding(data);
    if (encoding == UTF8) {
        return UTF8ToGBK(data);
    } else if (encoding == GBK) {
        return data;
    } else {
        return {};
    }
}

std::optional<std::wstring> StringConvertor::StringToWString(const std::string& data)
{
    StrEncoding encoding = GetStringEncoding(data);
    if (encoding == UTF8) {
        return CodePageToUTF16(CP_UTF8, data);
    } else if (encoding == GBK) {
        return CodePageToUTF16(CP_ACP, data);
    } else {
        return {};
    }
}

#endif
