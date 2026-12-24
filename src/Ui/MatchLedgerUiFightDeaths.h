#pragma once

#include <map>
#include <optional>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // Everyone who lies dead at a moment, which the game has them do until their next life: their last seconds, up to the
    // kill, and their fall. OthersEarlier is as FightPicture's.
    std::map<int, FightPose::Track> DeadBodies(const Snapshot& s, const Fight& fight, double moment, int watching, double othersEarlier, bool mayLoad);
    // DoingsOf for one of them: the kill ended what they were using.
    FightPose::Doings DoingsOfDead(const Snapshot& s, const FightPose::Track& body);

    // A death that is only feigned, as Terminus's with his ultimate charged. He lies there until he uses it, then puts himself
    // together in the body he died in. Without that the game kills him for good, which the kill log doesn't say again.
    struct FeignedDeath {
        double killedAt = 0, endsAt = 0;
        std::optional<double> risesAt;
    };

    // The last one in the ten seconds before a moment.
    std::optional<FeignedDeath> LastFeignedDeath(const Snapshot& s, int player, double moment);

} // namespace MatchLedger::Ui::Detail
