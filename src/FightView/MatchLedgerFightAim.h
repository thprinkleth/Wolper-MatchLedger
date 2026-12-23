#pragma once

#include <optional>
#include <span>
#include "FightView/MatchLedgerFightPose.h"

// Where a player aims at a moment of a recording, from everything it holds about that. Their aim as the recording
// kept it, or failing that their points', is followed between shots, and at each primary shot it moves toward the way
// that shot went, which the game sends far more exactly than it sends where anyone looks: short of what the weapon's
// spread could have thrown it, and as far as that weapon's shots are found to go where their player looks. A moment's
// aim depends on the recording and the moment alone.
namespace MatchLedger::FightAim {
    // In degrees. Yaw is on whichever turn of the circle its source was.
    struct Aim {
        float yaw = 0, pitch = 0;
    };

    // A player's place between the points either side of a moment, on a curve through them and their neighbours that
    // never passes a point's value. Nothing where those two don't join up into one stretch of movement.
    std::optional<Position> PlaceAt(std::span<const TrackRecord> points, double time);
    // Nothing where the recording holds no aim near the moment at all. The dead keep the one they were killed with.
    std::optional<Aim> At(const FightPose::Track& track, double time);
    // Their aim as the recording kept it and no more, neither evened out nor set right by their shots: one look-up,
    // for a camera that follows them from outside and averages many of these.
    std::optional<Aim> KeptAt(const FightPose::Track& track, double time);
    // The way their body faces, which the game turns after their aim for everyone but themselves. Nothing, and for the dead,
    // as with At.
    std::optional<Aim> FacingAt(const FightPose::Track& track, double time);
} // namespace MatchLedger::FightAim
