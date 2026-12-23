#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "Assets/MatchLedgerObjectiveMap.h"
#include "Model/MatchLedgerStreams.h"

// Whom the payload moves: it carries those who stand on it and pushes along those in its way. The game's animation trees
// go by the pawn's own velocity, so their legs stand still meanwhile, where their points say that they go.
namespace MatchLedger::FightPose {
    // A player's points less what the payload moved them, and how far they had gone along the floor by each.
    struct OwnSteps {
        std::vector<TrackRecord> points;
        std::vector<float> travelled;
    };

    // Worked out once for a match, and on from there while it is recorded.
    class PayloadRides {
    public:
        explicit PayloadRides(std::shared_ptr<const ObjectiveMap::Map> map);
        // Of a player's whole track, null where the payload never moved them.
        std::shared_ptr<const OwnSteps> Of(std::size_t player, std::span<const TrackRecord> points, std::span<const float> travelled, std::span<const ObjectiveRecord> objective);

    private:
        using Place = std::array<float, 3>;

        // What was worked out from this many records. The first `settled` points stay as they are.
        struct Rider {
            std::size_t points = 0;
            std::size_t objective = 0;
            std::size_t settled = 1;
            std::shared_ptr<OwnSteps> steps;
        };

        void Follow(std::span<const ObjectiveRecord> objective);
        std::optional<Place> PlaceAt(float clock) const;
        // How much of the way to a point from the one before it the payload made: all of it for a player who stands on it or
        // whom it pushes along, its own for one who walks on it.
        Place Carried(std::span<const TrackRecord> points, std::size_t at) const;

        std::shared_ptr<const ObjectiveMap::Map> map_;
        std::vector<std::optional<Place>> places_; // Every PlaceStep seconds, none while there is no payload.
        std::size_t followed_ = 0;                 // As many of the objective's records as the places are from.
        float settled_ = 0;                        // Until when they stay as they are.
        std::vector<Rider> riders_;
    };
} // namespace MatchLedger::FightPose
