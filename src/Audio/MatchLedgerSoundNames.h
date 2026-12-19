#pragma once

#include <cstdint>

namespace MatchLedger::SoundCapture {

    // Wwise FNV-1 hash matching AK::SoundEngine::GetIDFromString.
    std::uint32_t NameId(const wchar_t* name);

    struct EventName {
        std::uint32_t id = 0;
        std::uint8_t side = 0;         // SoundSideFlag inferred from the name.
        std::uint32_t thirdPerson = 0; // Hash with "_1p" removed when SoundFirstPerson is set.
    };

    EventName ReadEventName(const wchar_t* name);

    // The game's own GetIDFromString, for names past ASCII; without it they hash to 0.
    void UseGameIds(std::uint32_t (*idFromString)(const wchar_t*));

} // namespace MatchLedger::SoundCapture
