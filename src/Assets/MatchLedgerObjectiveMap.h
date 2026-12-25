#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// What a map places in the world, read from its persistent package: the routes the payload follows from each capture point,
// which bot the payload is, from the spawn table of the point's factories, where the game's play of the game poses its champion, and
// the parts of the map that have a name.
namespace MatchLedger::ObjectiveMap {
    // A spline chain walked into short straight steps, in engine units.
    struct Route {
        std::vector<std::array<float, 3>> points;
        std::vector<float> along; // Distance from the start to each point.
        struct Place {
            std::array<float, 3> at;
            float yaw = 0, pitch = 0; // Degrees, as the route heads there.
        };

        [[nodiscard]] float Length() const {
            return along.empty() ? 0 : along.back();
        }

        // Distance is clamped to the route. The route must have two points or more.
        [[nodiscard]] Place At(float distance) const;
    };

    struct CapturePoint {
        std::array<float, 3> at{};
        // The route the payload takes when task force 1 or 2 attacks from here.
        std::array<Route, 2> routes;
        // The bot that task force's factory here makes, which is the payload: DATA_SET_BOTS' id, 0 when unknown.
        std::array<int, 2> payloadBots{};
    };

    // The actor the play of the game camera looks at. Not on the floor: the map's designers left it up to 120 units above.
    struct Stage {
        std::array<float, 3> at{};
        float yaw = 0; // Degrees.
    };

    // A part of the map that the game names over the health of whoever is in it (TgMapCalloutVolume).
    struct Area {
        // Convex: within it a place weighted by the first three numbers of each side comes to no more than the fourth.
        struct Hull {
            std::array<float, 3> low{}, high{};
            std::vector<std::array<float, 4>> sides;
        };

        std::string name;
        std::vector<Hull> hulls;

        // Whether a box round a place reaches into it, by half its size.
        [[nodiscard]] bool Touches(const std::array<float, 3>& middle, const std::array<float, 3>& half) const;
    };

    struct Map {
        std::vector<CapturePoint> points;
        std::optional<Stage> playOfTheGame;
        std::vector<Area> areas;
    };

    // Reads the map once, in the background. Null until it is read.
    void Request(const std::string& map);
    std::shared_ptr<const Map> Get(const std::string& map);
    // Blocking, for tests. Asks Tempest's tool for the payload's bot, so never on the tool's own thread.
    Map Read(const std::string& map);
} // namespace MatchLedger::ObjectiveMap
