#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <initializer_list>
#include <string>
#include <string_view>

namespace MatchLedger::Text {

    inline std::string Lower(std::string text) {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    inline std::string Lower(std::string_view text) {
        return Lower(std::string(text));
    }

    // Of a letter in any alphabet, itself where it has none.
    inline std::uint32_t Capital(std::uint32_t letter) {
        if (letter > 0xFFFF) return letter;
#ifdef _WIN32
        // The runtime's towupper knows only a to z here, and CharUpperW takes a single letter in place of a pointer.
        return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(CharUpperW(reinterpret_cast<LPWSTR>(static_cast<std::uintptr_t>(letter)))));
#else
        return static_cast<std::uint32_t>(std::towupper(static_cast<std::wint_t>(letter)));
#endif
    }

    inline bool SameName(std::string_view a, std::string_view b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
    }

    inline std::string LastName(std::string_view path) {
        const std::size_t dot = path.rfind('.');
        return std::string(dot == std::string_view::npos ? path : path.substr(dot + 1));
    }

    inline bool ContainsAny(std::string_view text, std::initializer_list<const char*> needles) {
        for (const char* needle : needles) {
            if (text.find(needle) != std::string_view::npos) return true;
        }
        return false;
    }

#ifdef _WIN32
    inline std::string Utf8FromWide(const wchar_t* wide, int wideLength = -1) {
        if (!wide) return {};
        if (wideLength == 0) return {};
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, wideLength, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) return {};

        const int outputSize = wideLength < 0 ? bytes - 1 : bytes;
        if (outputSize <= 0) return {};

        std::string out(static_cast<std::size_t>(outputSize), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide, wideLength, out.data(), bytes, nullptr, nullptr);
        return out;
    }
#else
    // wchar_t holds whole code points (UTF-32) here. Ones that aren't characters become U+FFFD, as on Windows.
    inline std::string Utf8FromWide(const wchar_t* wide, int wideLength = -1) {
        if (!wide) return {};
        const std::size_t length = wideLength < 0 ? std::wcslen(wide) : static_cast<std::size_t>(wideLength);
        std::string out;
        out.reserve(length);
        for (std::size_t i = 0; i < length; ++i) {
            auto code = static_cast<std::uint32_t>(wide[i]);
            if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) code = 0xFFFD;
            if (code < 0x80) {
                out += static_cast<char>(code);
            } else if (code < 0x800) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
        }
        return out;
    }
#endif

    inline std::string Utf8FromWide(std::wstring_view wide) {
        return wide.empty() ? std::string() : Utf8FromWide(wide.data(), static_cast<int>(wide.size()));
    }

} // namespace MatchLedger::Text
