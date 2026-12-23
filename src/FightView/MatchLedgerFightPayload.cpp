#include "FightView/MatchLedgerFightPayload.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>
#include "FightView/MatchLedgerFightPoseInternal.h"
#include "Model/MatchLedgerPlayback.h"

namespace MatchLedger::FightPose {
    namespace {
        // The payload's progress comes about once a second.
        constexpr float PlaceStep = 0.5f;
        // How far back a new record of its progress still changes where it was.
        constexpr float Unsettled = 3;

        std::optional<std::array<float, 3>> PlaceBy(std::span<const ObjectiveRecord> objective, const ObjectiveMap::Map& map, float clock) {
            const auto payload = Playback::PayloadAt(objective, clock);
            if (!payload || payload->attackers < 1 || payload->attackers > 2 || map.points.empty()) return std::nullopt;
            const ObjectiveMap::Route& route = map.points.front().routes[payload->attackers - 1];
            if (route.points.size() < 2) return std::nullopt;
            return route.At(payload->share * route.Length()).at;
        }

        void Append(OwnSteps& steps, std::span<const TrackRecord> points, const std::array<float, 3>& carried) {
            const std::size_t at = steps.points.size();
            const TrackRecord &from = points[at - 1], &to = points[at];
            const TrackRecord last = steps.points.back();
            TrackRecord own = to;
            own.x = last.x + (to.x - from.x - carried[0]);
            own.y = last.y + (to.y - from.y - carried[1]);
            own.z = last.z + (to.z - from.z - carried[2]);
            const bool joined = to.at - from.at <= LongestTrackGap;
            steps.points.push_back(own);
            steps.travelled.push_back(steps.travelled.back() + (joined ? std::hypot(own.x - last.x, own.y - last.y) : 0));
        }
    } // namespace

    PayloadRides::PayloadRides(std::shared_ptr<const ObjectiveMap::Map> map) : map_(std::move(map)) {}

    void PayloadRides::Follow(std::span<const ObjectiveRecord> objective) {
        if (followed_ == objective.size()) return;
        followed_ = objective.size();
        places_.resize((std::min)(places_.size(), static_cast<std::size_t>(settled_ / PlaceStep)));
        const float newest = objective.back().at;
        while (static_cast<float>(places_.size()) * PlaceStep <= newest + PlaceStep)
            places_.push_back(PlaceBy(objective, *map_, static_cast<float>(places_.size()) * PlaceStep));
        settled_ = (std::max)(0.0f, newest - Unsettled);
    }

    std::optional<PayloadRides::Place> PayloadRides::PlaceAt(float clock) const {
        const float steps = (std::max)(clock, 0.0f) / PlaceStep;
        const auto step = static_cast<std::size_t>(steps);
        if (step + 1 >= places_.size() || !places_[step] || !places_[step + 1]) return std::nullopt;
        const float share = steps - static_cast<float>(step);
        Place place = *places_[step];
        for (std::size_t axis = 0; axis < place.size(); ++axis)
            place[axis] += ((*places_[step + 1])[axis] - place[axis]) * share;
        return place;
    }

    PayloadRides::Place PayloadRides::Carried(std::span<const TrackRecord> points, std::size_t at) const {
        // The cart is 124 long and 90 wide with its deck 110 over the route, where a pawn's middle is at least half a pawn
        // higher and one on the ground lower.
        constexpr float Reach = 170;
        constexpr float Deck = 110;
        // Its reported progress is even over this long either side.
        constexpr float Even = 0.5f;
        // Whoever stands goes exactly its way, at its speed, which is not in the recording but never more than this
        // (TgPawn_LanePusherBase.r_fTrackGroundSpeed). Nobody walks as slowly along it.
        constexpr float FastestPayload = 200;
        constexpr float SameWay = 20;
        const TrackRecord &from = points[at - 1], &to = points[at];
        const float seconds = to.at - from.at, middle = (from.at + to.at) / 2;
        if (seconds <= 0 || seconds > LongestTrackGap || Detail::Falling(from) || Detail::Falling(to)) return {};
        const auto place = PlaceAt(middle), before = PlaceAt(middle - Even), after = PlaceAt(middle + Even);
        if (!place || !before || !after) return {};

        const float goesX = ((*after)[0] - (*before)[0]) / (2 * Even), goesY = ((*after)[1] - (*before)[1]) / (2 * Even);
        const float besideX = from.x - (*place)[0], besideY = from.y - (*place)[1];
        if (std::hypot(goesX, goesY) <= Detail::StillSpeed || std::hypot(besideX, besideY) > Reach) return {};
        const float heading = std::atan2(goesY, goesX) * 180 / std::numbers::pi_v<float>;
        const Detail::Motion motion = Detail::MotionAt(points, static_cast<int>(at) - 1, middle, heading);
        if (motion.speed <= Detail::StillSpeed) return {};

        const bool onDeck = from.z - (*place)[2] > Deck;
        const bool inItsWay = besideX * goesX + besideY * goesY > 0;
        const bool stands = motion.speed <= FastestPayload && std::abs(motion.direction) <= SameWay;
        if (stands && (onDeck || inItsWay)) return {to.x - from.x, to.y - from.y, to.z - from.z};
        return onDeck ? Place{goesX * seconds, goesY * seconds, 0} : Place{};
    }

    std::shared_ptr<const OwnSteps> PayloadRides::Of(std::size_t player, std::span<const TrackRecord> points, std::span<const float> travelled, std::span<const ObjectiveRecord> objective) {
        Follow(objective);
        if (player >= riders_.size()) riders_.resize(player + 1);
        Rider& rider = riders_[player];
        if (rider.points == points.size() && rider.objective == objective.size()) return rider.steps;
        rider.points = points.size();
        rider.objective = objective.size();

        // A track of the same picture may still lie in the steps from before.
        if (rider.steps.use_count() > 1) rider.steps = std::make_shared<OwnSteps>(*rider.steps);
        if (rider.steps) {
            rider.steps->points.resize(rider.settled);
            rider.steps->travelled.resize(rider.settled);
        }
        for (std::size_t at = rider.settled; at < points.size(); ++at) {
            const Place carried = Carried(points, at);
            if (!rider.steps && carried != Place{}) {
                const auto count = static_cast<std::ptrdiff_t>(at);
                rider.steps = std::make_shared<OwnSteps>(OwnSteps{{points.begin(), points.begin() + count}, {travelled.begin(), travelled.begin() + count}});
            }
            if (rider.steps) Append(*rider.steps, points, carried);
            if (points[at].at < settled_) rider.settled = at + 1;
        }
        return rider.steps;
    }
} // namespace MatchLedger::FightPose
