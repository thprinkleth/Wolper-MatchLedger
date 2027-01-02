#pragma once

#include "Ui/MatchLedgerUiCommon.h"

namespace MatchLedger::Ui::Detail::Legacy {
    // Match Ledger 5.5.0 used the team colours for the two weapon slots.
    inline constexpr ImU32 AbilityQColor = IM_COL32(142, 124, 195, 255);
    inline constexpr ImU32 AbilityFColor = IM_COL32(42, 166, 126, 255);
    inline constexpr ImU32 AbilityUltColor = IM_COL32(179, 139, 58, 255);

    inline constexpr ImU32 PassiveColor = IM_COL32(196, 112, 142, 255);
    inline constexpr ImU32 ItemsColor = IM_COL32(128, 152, 82, 255);

    inline constexpr std::array<SourceSlot, 5> DamageSourceSlots{{
        {"Weapon", 1, AllyColor},
        {"Alt fire", 16, EnemyColor},
        {"Q", 3, AbilityQColor},
        {"F", 4, AbilityFColor},
        {"Ultimate", 2, AbilityUltColor},
    }};

    inline constexpr std::array<SourceSlot, 7> HealingSourceSlots{{
        {"Weapon", 1, AllyColor},
        {"Alt fire", 16, EnemyColor},
        {"Q", 3, AbilityQColor},
        {"F", 4, AbilityFColor},
        {"Ultimate", 2, AbilityUltColor},
        {"Passive", HealSources::PassiveSlot, PassiveColor},
        {"Items", HealSources::ItemSlot, ItemsColor},
    }};

    inline int statsFilter = 0;
    int SearchPage();
    void Header(const Snapshot* s, bool recording);
    void OverviewPage(const Snapshot& s);
    void RankingsPage(const Snapshot& s);
    void StatsPage(const Snapshot& s);
    void HistoryPage();
    void SavedMatchesCard(ImVec2 size);
    void PlayerInspector(const Snapshot& s, int id, ImVec2 size);
    void PlayerButton(const Player& p, float width, float height);
    void OpenCheatCheck(int playerId);
    void DetectionHelp(const CombatStats& combat);
    // How sure the check is and what it found, each in a pill, ending at `right`. Returns their width.
    float DetectionPills(const Player& p, const char* noData, float right, float y, float scale);
} // namespace MatchLedger::Ui::Detail::Legacy
