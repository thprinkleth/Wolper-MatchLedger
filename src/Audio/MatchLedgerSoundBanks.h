#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"

// Maps Wwise event IDs to the .pck banks that define them. After a match the game unloads every
// champion's banks except the local player's, so playback reloads the needed banks by name.
namespace MatchLedger::SoundBanks {

    struct Bank {
        std::wstring name; // Bank name as passed to LoadBank: the .pck stem.
    };

    class Index {
    public:
        // Reads every package's bank table and HIRC event list; missing or damaged files are skipped.
        static Index Read(const std::filesystem::path& cooked);

        // Greedily picks banks covering these events, preferring banks that cover the most wanted events.
        std::vector<const Bank*> BanksFor(std::span<const std::uint32_t> events) const;

    private:
        std::vector<Bank> banks_;
        // Sorted (event, bankIndex) pairs, one per bank defining the event.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> events_;
    };

    // Sorted event IDs heard by every player (match/objective announcer lines and objective stings).
    std::vector<std::uint32_t> EveryonesEvents(const std::filesystem::path& cooked);

    // HUD hit-marker (UIHudCenter.m_scHitMarker) and kill (UIHudCredits.m_scKill) events from TgClient.upk; 0 if unreadable.
    struct ScreenSounds {
        std::uint32_t hit = 0;
        std::uint32_t damageOverTime = 0;
        std::uint32_t shield = 0;
        std::uint32_t headshot = 0;
        std::uint32_t kill = 0;
    };

    ScreenSounds ReadScreenSounds(const GameFiles::Call& call);

    // What the player a device hits hears (TgPawn.PlayTakeHit): its damage type's m_TakeHitAkEvent, or
    // m_TakeHeadShotAkEvent on a headshot; 0 where the damage type has none, so the pawn's own plays.
    struct TakeHitSounds {
        std::uint32_t hit = 0;
        std::uint32_t headshot = 0;
    };

    std::map<int, TakeHitSounds> ReadTakeHitSounds(const GameFiles::Call& call, std::span<const int> devices);

    // Resolves the champion's Top Play intro voice event ("<VoicePack>_TR_TopPlay_Play") via UpkTool,
    // matching UTgGameDC_Chat::PlayVGSPOTG (skin voice pack when preferred and present, else champion's).
    std::uint32_t ReadTopPlayVoiceEvent(const GameFiles::Call& call, int profile, int skin, int voicePref);

} // namespace MatchLedger::SoundBanks
