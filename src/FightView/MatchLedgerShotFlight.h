#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "Model/MatchLedgerModel.h"

namespace MatchLedger::MapLook {
    struct Scene;
}

namespace MatchLedger::MapScene {
    struct Scene;
}

// Where a projectile goes once fired and where it stops: on a map's solid surfaces, on a player, at its
// range, or lying where it landed. Worked out once per shot on a background thread and kept, so a picture
// only evaluates a path at its moment, the same however that moment was reached. Engine units and seconds.
namespace MatchLedger::ShotFlight {
    // What a projectile's class and fire mode say about its flight.
    struct Ballistics {
        float speed = 0;   // Along the aim.
        float gravity = 0; // Upward acceleration, negative for a fall. 0 flies straight.
        float tossZ = 0;   // Upward speed added at launch.
        float range = 0;   // Straight distance from the launch at which it ends. 0 for none.
        float radius = 0;  // Of its explosion, 0 for none.
        // Off the map. 0 doesn't bounce; negative bounces until it comes to rest.
        int bounces = 0;
        float bounceDamping = 1; // The share of its speed a bounce keeps.
        // Off a floor and off a wall, the share kept goes from the first to the second as the hit gets more glancing,
        // as the game's bilinear bounce damping does. All 0 for bounceDamping alone.
        std::array<float, 2> floorDamping{}, wallDamping{};
        // Upward speed a falling bounce keeps at most, with only its sideways speed damped, as Dredge's shells do. 0 for none.
        float bounceUpLimit = 0;
        // How long after it first lands it goes off, as the game's land timer. 0 goes off once it lies still.
        float restSeconds = 0;
        // How long after launch it goes off whatever it is doing, as a timer set when it spawns. 0 for none.
        float fuseSeconds = 0;
        bool stopsAtPlayers = true;
        bool explodesAtRange = false;
        // Its burst at range faces the way it flew, where others face the world's X: TgProj_HammerSlam spawns Azaan's slam
        // turned as the projectile was (m_vSpawnRotation).
        bool burstAlongFlight = false;
        // Stopped by the map, it stays there, still going, until its range at its speed would have taken it.
        bool staysAtWalls = false;
        bool hitsWorld = true; // False for a class that passes through the map (bCollideWorld off), as Furia's Pyre Strike.
        // Drawn flying straight where it was aimed, though the game drops it, as Drogoz's Fire Spit (TgProj_Loogie). Gravity
        // stays the game's for finding the recording's detonations and player hits, which end it where the line is then;
        // the recording's stops on the map are left for the map along the line.
        bool straightToAim = false;
        // It runs along the ground the shooter stands on, the way they face, growing by growth for every unit it runs, as Raum's
        // stomp (TgProj_RaumStomp's m_fMaxStepUpAngle and m_fScaleIncreasePerFoot). One that passes through the map keeps
        // the height it started at, as Furia's Pyre Strike.
        bool hugsGround = false;
        float growth = 0;
        // A ground runner goes out as this many elements, fanned this many degrees apart (the mode's Shots Per Fire and the
        // class's m_fProjectileElementFanAngle): Raum's stomp is five crescents.
        int elements = 1;
        float fanDegrees = 0;
        bool operator==(const Ballistics&) const = default;
    };

    // The projectiles one recorded shot stands for, fanned about the vertical and fired one after another, as Vatu's three
    // kunai (TgDevice_Kunai, whose burst flashes its fire on the first shot only): projectile i is turned
    // (i - count / 2) * degrees, launched i * secondsApart after the shot.
    struct Burst {
        int count = 1;
        float degrees = 0;
        float secondsApart = 0;
    };

    // One stretch between bounces: position at a time since launch is from + velocity * t + gravity * t^2 / 2, t from start.
    struct Leg {
        float start = 0;
        Position from;
        std::array<double, 3> velocity{};
        float gravity = 0;
    };

    enum class End : std::uint8_t {
        Range,  // Gone at its range or the longest flight, with nothing hit. Its normal faces back along the flight.
        World,  // On a surface of the map.
        Player, // On a player.
        Rest    // Came to rest and went off after lying there.
    };

    struct Flight {
        std::vector<Leg> legs; // At least one.
        float ends = 0;        // Seconds after launch.
        End end = End::Range;
        Position stop;
        std::array<float, 3> normal{0, 0, 1}; // Of what it hit, facing back toward where it came from.
        bool recorded = false;                // The stop came from the recording, not a trace.
        float landed = -1;                    // When a land timer started on the floor, -1 for none.
        // Something else set it off where it was: the server's special explosion, as Drogoz's rocket sets off Fire Spit.
        bool detonated = false;
        // The projectile row the server spawned, from the ring, 0 where it holds no spawn of the shot. A device's script may
        // throw another than its mode's, as Sha Lin's bow throws Crippling Arrow's while it is loaded.
        int projectile = 0;
    };

    struct State {
        Position at;
        std::array<double, 3> velocity{};
    };

    // Where it is at this many seconds after launch, held at its stop after that.
    State StateAt(const Flight& flight, float since);

    // A map's solid triangles, found along a segment or a box's way.
    class Collision {
    public:
        // Triangles as three corners each, in engine units.
        explicit Collision(std::vector<std::array<float, 9>> triangles);
        struct Hit {
            float fraction = 0;
            std::array<float, 3> normal{};
        };

        std::optional<Hit> Trace(const Position& from, const Position& to) const;
        // The share of the way a box with sides along the axes, halfSize from its centre, goes before it touches the map.
        // What it touches from the start doesn't stop it.
        double SweepBox(const Position& from, const Position& to, double halfSize) const;
        std::size_t Triangles() const {
            return triangles_.size();
        }

        std::size_t Bytes() const;

    private:
        struct Node {
            float low[3], high[3];
            std::uint32_t first = 0, count = 0; // count 0: an inner node whose children are first and first + 1.
        };

        struct Triangle {
            float corner[3], edge1[3], edge2[3];
        };

        // Visits the triangles whose nodes, grown by `reach` to every side, the segment enters before `nearest`, nearer
        // nodes first. The visitor lowers `nearest` as it finds hits.
        template<typename Visit>
        void Walk(const float (&origin)[3], const float (&direction)[3], float reach, const float& nearest, Visit&& visit) const;

        std::vector<Node> nodes_;
        std::vector<Triangle> triangles_;
    };

    // What draws solid, so no leaves, glass or water, which the game's shots mostly pass. What stops a shot in the
    // game isn't read, so a few props stop one that passes them there, and the reverse.
    std::shared_ptr<const Collision> CollisionOf(const MapLook::Scene& scene);
    std::shared_ptr<const Collision> CollisionOf(const MapScene::Scene& scene);

    // A player a shot may hit, as an upright capsule around their recorded centre at a moment. Null where they aren't.
    using PlayerAt = std::function<std::optional<Position>(int target, float when)>;
    // A launch at `launchAt`, played out against the map and the targets, which are none when the recording says who was hit.
    Flight Simulate(const Position& from, const std::array<double, 3>& velocity, const Ballistics& ballistics, float launchAt, const Collision* world, std::span<const int> targets, const PlayerAt& playerAt);
    // The longest a flight is followed, past any weapon's range at its speed.
    constexpr float LongestFlight = 5;

    // The map's collision, built away from the presentation thread from whichever of its scenes reached the
    // GPU first. Holding the scene until then. Any thread.
    void UseMap(const std::string& map, std::shared_ptr<const MapLook::Scene> scene);
    void UseMap(const std::string& map, std::shared_ptr<const MapScene::Scene> scene);
    enum class WorldStatus {
        None, // No map given yet, or it was let go.
        Building,
        Ready
    };

    WorldStatus World();
    // The map's collision once built, else null. Any thread.
    std::shared_ptr<const Collision> WorldCollision();
    // What the game's camera behind a player can't pass (MapLook::Scene::cameraStops), and what is drawn where only the
    // plain look was read. Null until built. Any thread.
    std::shared_ptr<const Collision> CameraCollision();

    // One shot to follow: everything the background thread needs, so nothing points into the view.
    struct Shot {
        std::shared_ptr<const Streams> streams; // Kept alive while worked on.
        std::uint8_t shooter = NoStreamPlayer;  // Stream slot.
        std::size_t index = 0;                  // In the shooter's shots.
        Position start, aimEnd;
        Ballistics ballistics;
        std::array<int, StreamPlayers> teams{}; // By stream slot, -1 for none.
        // How far the recording reaches. A shot whose flight could outlast it is worked out again as it grows.
        float recordedUntil = 0;
        // Which projectile of the shot's burst this is, its aim end already turned for it.
        int burstIndex = 0;
        Burst burst;
    };

    // The flight once worked out, else null and asks for it. A flight found before the map was ready is
    // worked out again once it is. Presentation thread.
    std::shared_ptr<const Flight> Find(const Shot& shot);
    // Forgets every flight and the map.
    void Release();
} // namespace MatchLedger::ShotFlight
