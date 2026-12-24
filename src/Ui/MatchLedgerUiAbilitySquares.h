#pragma once

#include <optional>
#include <span>

#include "Ui/MatchLedgerUiFightScene.h"

namespace MatchLedger::Ui::Detail {

    struct ReloadUnderway {
        float at = 0, length = 0;
    };

    // The weapon's reload at a moment. Nothing says when one is cut short but the next shot. The clock is acting time
    // (ActionsLead).
    std::optional<ReloadUnderway> ReloadAt(const FightPose::Doings& doings, float clock);

    // What the squares of the ability row show the watched player at acting, `lead` seconds ahead of what the server says
    // of them. `magazine` is their weapon's, 0 when unknown.
    std::array<FightHud::Square, 5> AbilitySquaresAt(const PlayerStreams& streams, const FightPose::Doings& doings, const FightHud& hud, int champion, int magazine, float acting, float lead);

} // namespace MatchLedger::Ui::Detail
