#include "Audio/MatchLedgerSoundNames.h"

#include <string_view>
#include "Model/MatchLedgerModel.h"

namespace MatchLedger::SoundCapture {

    namespace {
        std::uint32_t (*gameIdFromString)(const wchar_t*) = nullptr;
    }

    void UseGameIds(std::uint32_t (*idFromString)(const wchar_t*)) {
        gameIdFromString = idFromString;
    }

    EventName ReadEventName(const wchar_t* name) {
        EventName read;
        if (!name) return read;

        // Wwise GetIDFromString hashes at most 258 characters, lowering ASCII A-Z only.
        constexpr int LongestName = 0x102;
        constexpr std::uint32_t Basis = 0x811c9dc5u;
        constexpr std::uint32_t Prime = 0x01000193u;
        const auto lower = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c; };

        std::uint32_t hash = Basis;
        std::uint32_t without = Basis;
        bool firstPerson = false;
        int skipping = 0;

        for (int i = 0; i < LongestName && name[i]; ++i) {
            const wchar_t c = lower(name[i]);
            if (c >= 0x80) {
                read.id = gameIdFromString ? gameIdFromString(name) : 0;
                return read;
            }

            if (!firstPerson && c == L'_' && lower(name[i + 1]) == L'1' && lower(name[i + 2]) == L'p' && (name[i + 3] == L'_' || !name[i + 3])) {
                firstPerson = true;
                skipping = 3;
            }

            hash = (hash * Prime) ^ static_cast<std::uint32_t>(c);
            if (skipping)
                --skipping;
            else
                without = (without * Prime) ^ static_cast<std::uint32_t>(c);
        }

        read.id = hash;
        if (firstPerson) {
            read.side |= SoundFirstPerson;
            read.thirdPerson = without;
        }
        const auto startsWith = [&](std::wstring_view prefix) {
            for (std::size_t i = 0; i < prefix.size(); ++i)
                if (lower(name[i]) != prefix[i]) return false;
            return true;
        };
        // Damage alerts are the sounds of being hit, which the game plays only for the player who was hit.
        if (startsWith(L"ui_") || startsWith(L"pc_shared_damagealert_")) read.side |= SoundOwnScreen;
        return read;
    }

    std::uint32_t NameId(const wchar_t* name) {
        return ReadEventName(name).id;
    }

} // namespace MatchLedger::SoundCapture
