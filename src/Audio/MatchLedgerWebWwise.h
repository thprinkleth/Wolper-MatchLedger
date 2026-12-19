#pragma once

#include "Audio/MatchLedgerWwiseApi.h"

// The browser viewer's sound engine: the calls the replay player makes of the game's Wwise, played from the game's
// own sound packages (MatchLedgerWwiseBank) through one mixer on the browser's audio thread (MatchLedgerWebMixer).
// Events, their actions, random, sequence, switch, blend and layer containers, mix properties, buses, game parameter
// and distance curves work as in Wwise; effects are left out.
namespace MatchLedger::WebWwise {

    WwiseApi::Wwise Engine();

    // How fast everything plays, 0.1 to 4, as the game's sound output follows a replay's speed.
    void SetOutputRate(float rate);

    // Once a frame on the page's main thread, where the engine's calls come from: runs delayed actions, hands
    // fetched sounds to the page and follows emitters.
    void Pump();

} // namespace MatchLedger::WebWwise
