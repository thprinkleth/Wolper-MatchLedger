#pragma once

#include <map>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // Everyone who lies dead at a moment, which the game has them do until their next life: their last seconds, up to the
    // kill, and their fall. OthersEarlier is as FightPicture's.
    std::map<int, FightPose::Track> DeadBodies(const Snapshot& s, const Fight& fight, double moment, int watching, double othersEarlier, bool mayLoad);
    // DoingsOf for one of them: the kill ended what they were using.
    FightPose::Doings DoingsOfDead(const Snapshot& s, const FightPose::Track& body);

} // namespace MatchLedger::Ui::Detail
