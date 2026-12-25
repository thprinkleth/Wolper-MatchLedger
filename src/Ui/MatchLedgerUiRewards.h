#pragma once

#include <span>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // Everything the game paid a player for in the match and told them with a line, in time order. The notes are the match's
    // kills and assists. Worked out once for each player of a snapshot's streams, and again as a running match adds to them.
    std::span<const Playback::RewardNote> RewardsOf(const Snapshot& s, const Player& player, std::span<const Playback::KillNote> notes);

} // namespace MatchLedger::Ui::Detail
