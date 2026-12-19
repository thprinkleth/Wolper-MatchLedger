#pragma once

#include <span>
#include <string_view>
#include "Model/MatchLedgerModel.h"

namespace SDK {
    class ATgPawn;
    class ATgRepInfo_Player;
} // namespace SDK

// The cheat check. Its rules live in a private repository checked out at cheatcheck/; a build without it
// compiles MatchLedgerCombatPlaceholder.cpp instead, which checks no one.
namespace MatchLedger::Combat {
    struct Participant {
        SDK::ATgPawn* pawn = nullptr;
        int id = 0;
        SDK::ATgRepInfo_Player* pri = nullptr;
    };

    // Whether this build has the cheat check.
    bool Available();

    // Game thread, before the first match.
    void Start();
    void Begin(const Snapshot& snapshot);
    void Collect(std::span<const Participant> players, double seconds);

    // Call after Model::Finish so final aim habits are counted first.
    void Finish(Model& model);
    bool Apply(Model& model);

    // A saved player's findings, judged again by the current rules.
    void Restore(Player& player, std::span<const CheatFinding> saved);

    // Older saves name only the flagged card, without its "Card 2: " slot.
    void RestoreCard(Player& player, std::string_view card);
} // namespace MatchLedger::Combat
