#pragma once

#include <array>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    // What a reload of the weapon does round the crosshair. The clock is acting time (ActionsLead), the magazine a full one.
    FightHud::Reload ReloadShownAt(const FightPose::Doings& doings, float clock, int magazine);

    // Whose weapon and alternate fire the first two squares are of, and whether those refuse to fire.
    struct SquaresStance {
        bool second = false;
        bool refused = false;
    };

    // What the squares of the ability row show the watched player at acting, `lead` seconds ahead of what the server says
    // of them.
    std::array<FightHud::Square, 5> AbilitySquaresAt(const PlayerStreams& streams, const FightPose::Doings& doings, const FightHud& hud, int champion, SquaresStance stance, float acting, float lead);

} // namespace MatchLedger::Ui::Detail
