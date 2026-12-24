#pragma once

#include <array>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // What a reload of the weapon does round the crosshair. The clock is acting time (ActionsLead).
    FightHud::Reload ReloadShownAt(const FightPose::Doings& doings, float clock);

    // What the squares of the ability row show the watched player at acting, `lead` seconds ahead of what the server says
    // of them.
    std::array<FightHud::Square, 5> AbilitySquaresAt(const PlayerStreams& streams, const FightPose::Doings& doings, const FightHud& hud, int champion, float acting, float lead);

} // namespace MatchLedger::Ui::Detail
