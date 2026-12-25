#pragma once

#include <array>
#include <span>
#include <vector>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // A press and the server's word of it are off ActionsLead by no more than this.
    constexpr float LongestAnswer = 0.12f;

    // A recording has its player's doings as the server's word of them came back, a round trip and up to a tick later, never the
    // same twice. Here each stands where their own game did it, ActionsLead later as all of theirs, so that taking the lead off
    // gives the moment of the key press. Without their key presses all but what only the server does stays as it was.
    struct OwnDoings {
        std::array<std::vector<AbilityRecord>, ChampionMoves::AbilitySlots> abilities;
        std::vector<FlashRecord> flash;
        std::vector<ShotRecord> shots; // In the recording's order, one for each of its.
    };

    // Null for anyone but the recording's player, and while it still runs. Good until another match is asked for.
    const OwnDoings* OwnDoingsOf(const Snapshot& s, int id);

    // How long before its record a shot shows, by its place among its player's: `lead` is their ActionsLead.
    inline double LeadOfShot(const OwnDoings* own, std::span<const ShotRecord> shots, std::size_t index, double lead) {
        return own && index < own->shots.size() ? lead + shots[index].at - own->shots[index].at : lead;
    }

} // namespace MatchLedger::Ui::Detail
