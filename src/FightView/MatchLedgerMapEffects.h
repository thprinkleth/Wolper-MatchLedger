#pragma once

#include <span>
#include <string>
#include <vector>
#include "FightView/MatchLedgerEffects.h"
#include "FightView/MatchLedgerFightView.h"
#include "FightView/MatchLedgerMapLook.h"
#include "Model/MatchLedgerPlayback.h"

// The effects a map plays by itself, which its emitter actors start as the level loads: torches, waterfalls' mist,
// glowing crystals, portals and the like. They run on the replay's clock from a start long before the match, so any
// moment shows them settled, and the same however it was reached. Those on its spawn gates run as the gates open and shut.
namespace MatchLedger::MapEffects {
    // The emitters of the map whose look has just been read, in place of any other map's. Any thread.
    void UseMap(const std::string& map, std::vector<MapLook::Emitter> emitters);
    // Adds the map's effects the camera may see at this moment of the match. A team-coloured one shows its friendly side to
    // its own team and its other side to the other, as to the team of whoever's view this is; with no team, its friendly
    // side. With mayLoad, asks for the systems of those in view. gates is the recording's, as Playback::GateChanges gives
    // them. Any thread.
    void Place(const std::string& map, const FightView::Camera& camera, double clock, std::span<const Playback::GateChange> gates, int viewersTeam, bool mayLoad, std::vector<Effects::Placement>& out);
    void Release();
} // namespace MatchLedger::MapEffects
