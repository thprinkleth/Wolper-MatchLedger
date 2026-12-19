#include "Storage/MatchLedgerClientId.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>

#include <array>
#include <cstddef>
#include <string_view>

#include "Support/MatchLedgerText.h"
#include "src/Platform/ObfuscatedString.hpp"

namespace MatchLedger {
    namespace {
        using namespace Wolper::Obfuscation::Literals;

        auto ClientIdKey() noexcept {
            return L"Software\\LowRezStudio\\TempestCrashReports"_obf;
        }

        auto ClientIdValue() noexcept {
            return L"InstallationId"_obf;
        }

        // The launcher's own check: a version 4 UUID in lower case.
        bool ValidClientId(std::string_view id) {
            if (id.size() != 36 || id[14] != '4' || std::string_view("89ab").find(id[19]) == std::string_view::npos) return false;
            for (std::size_t at = 0; at < id.size(); ++at) {
                const bool dash = at == 8 || at == 13 || at == 18 || at == 23;
                if (dash ? id[at] != '-' : std::string_view("0123456789abcdef").find(id[at]) == std::string_view::npos) return false;
            }
            return true;
        }

        std::string StoredClientId() {
            wchar_t text[64]{};
            DWORD bytes = sizeof(text) - sizeof(wchar_t);
            if (RegGetValueW(HKEY_CURRENT_USER, ClientIdKey().c_str(), ClientIdValue().c_str(), RRF_RT_REG_SZ, nullptr, text, &bytes) != ERROR_SUCCESS) return {};

            const std::string id = Text::Lower(Text::Utf8FromWide(std::wstring_view(text)));
            return ValidClientId(id) ? id : std::string{};
        }

        std::wstring NewClientId() {
            std::array<unsigned char, 16> bytes{};
            if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};

            bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0f) | 0x40);
            bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3f) | 0x80);
            static constexpr wchar_t digits[] = L"0123456789abcdef";
            std::wstring id;
            for (std::size_t at = 0; at < bytes.size(); ++at) {
                if (at == 4 || at == 6 || at == 8 || at == 10) id += L'-';
                id += digits[bytes[at] >> 4];
                id += digits[bytes[at] & 15];
            }
            return id;
        }
    } // namespace

    std::string TempestClientId() {
        if (auto stored = StoredClientId(); !stored.empty()) return stored;

        const std::wstring id = NewClientId();
        if (id.empty()) return {};

        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, ClientIdKey().c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return {};

        RegSetValueExW(key, ClientIdValue().c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(id.c_str()), static_cast<DWORD>((id.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);

        // Read back, so that what is sent is what the launcher will find.
        return StoredClientId();
    }
} // namespace MatchLedger
