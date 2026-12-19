#include "Model/MatchLedgerCombat.h"

// Stands in for the cheat check where its private repository is not checked out: no one is checked, and
// findings in saves made with it are not shown.
namespace MatchLedger::Combat {
    bool Available() {
        return false;
    }

    void Start() {}

    void Begin(const Snapshot&) {}

    void Collect(std::span<const Participant>, double) {}

    void Finish(Model&) {}

    bool Apply(Model&) {
        return false;
    }

    void Restore(Player& player, std::span<const CheatFinding>) {
        player.combat = {};
    }

    void RestoreCard(Player& player, std::string_view) {
        player.combat = {};
    }
} // namespace MatchLedger::Combat
