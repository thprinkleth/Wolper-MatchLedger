#pragma once

#include <cstdint>
#include <vector>

// Pure broadcast camera cut planner for play-of-the-game replays.
namespace MatchLedger::PlayDirector {

    // Every shot outside the eyes moves.
    enum class Shot : std::uint8_t {
        Eyes,
        Orbit,   // A slow arc round the player.
        PushIn,  // From high and wide in to their back, into the eyes that follow.
        PullOut, // Out of their back, up and wide.
        Crane,   // Rising over them, or coming down to them before the eyes.
        FlyBy,   // A sweep past them.
        Track,   // Alongside them as they run.
        Duel,    // Over their shoulder at whom they fight.
        Front    // In front of them, low, for their ultimate.
    };

    struct Cut {
        double at = 0.0;
        Shot shot = Shot::Eyes;
        int opponent = 0;
    };

    struct Hit {
        double at = 0.0;
        int target = 0;
    };

    struct Stretch {
        double from = 0.0;
        double to = 0.0;
    };

    struct Moments {
        double start = 0.0;
        double end = 0.0;
        std::vector<double> kills;
        std::vector<double> ultimates;
        std::vector<Hit> hits;
        // While the player covers ground fast.
        std::vector<Stretch> runs;
    };

    struct Plan {
        double start = 0.0;
        double end = 0.0;
        std::vector<Cut> cuts;

        const Cut& CutAt(double clock) const;
        double EndOf(std::size_t cut) const;
    };

    enum class Pace : std::uint8_t {
        Calm,
        Energetic
    };

    Plan Make(const Moments& moments, Pace pace);

} // namespace MatchLedger::PlayDirector
