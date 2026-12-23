#pragma once

#include "Audio/MatchLedgerWwiseApi.h"

// A small Wwise of Wolper's own: the calls the replay player makes of the game's, played from the game's own sound
// packages (MatchLedgerWwiseBank) through one mixer (MatchLedgerSoundMixer). It is the browser viewer's sound, and on
// Windows that of a saved clip, which the game's Wwise could only play as fast as one listens.
// Events, their actions, random, sequence, switch, blend and layer containers, mix properties, buses, game parameter
// and distance curves work as in Wwise; effects are left out.
namespace MatchLedger::SoundEngine {

    WwiseApi::Wwise Engine();

    // How fast everything plays, 0.1 to 4, as the game's sound output follows a replay's speed.
    void SetOutputRate(float rate);

    // Once a frame on the thread the engine's calls come from, the page's main one in the browser: runs delayed actions,
    // hands fetched sounds to the page and follows emitters.
    void Pump();

#ifdef _WIN32
    // Forgets every bank, object and voice.
    void Reset();
#endif

} // namespace MatchLedger::SoundEngine
