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
#include "Model/MatchLedgerPellets.h"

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
    // How a flight changes along the way, by its fire mode's curves. One without a table changes nothing.
    struct Changes {
        Pellets::Curve speed; // The share of its speed, by the share of lifeSeconds it has flown.
        float lifeSeconds = 0;
        Pellets::Curve gravity, drag; // The share of its gravity and the drag itself, by the seconds it has flown.
    };

    // What a projectile's class and fire mode say about its flight.
    struct Ballistics {
        int mode = 0;      // The fire mode's ID, which the server sends with a spawn.
        float speed = 0;   // Along the aim.
        float gravity = 0; // Upward acceleration, negative for a fall. 0 flies straight.
        float drag = 0;    // The share of its speed the air takes from it each second, as from Mal'Damba's shots.
        float tossZ = 0;   // Upward speed added at launch.
        float range = 0;   // Straight distance from the launch at which it ends. 0 for none.
        float radius = 0;  // Of its explosion, 0 for none.
        // One that can leave its weapon slower than speed, falling more the slower it is: this slow it falls by leastSpeedGravity,
        // as an arrow of Sha Lin's let go at once. 0 for none.
        float leastSpeed = 0;
        float leastSpeedGravity = 0;
        std::shared_ptr<const Changes> changes; // Null for most.
        // Off the map. 0 doesn't bounce; negative bounces until it comes to rest.
        int bounces = 0;
        float bouncedGravity = 0;   // From its first bounce on, 0 for the same: Vivian's ward (TgProj_ChurchillWard.GetGravityZ).
        bool stopsOnFloors = false; // Bounces off walls alone (m_bExplodeOnFloor).
        float bounceDamping = 1;    // The share of its speed a bounce keeps.
        // Off a floor and off a wall, the share kept goes from the first to the second as the hit gets more glancing,
        // as the game's bilinear bounce damping does. All 0 for bounceDamping alone.
        std::array<float, 2> floorDamping{}, wallDamping{};
        // Upward speed a falling bounce keeps at most, with only its sideways speed damped, as Dredge's shells do. 0 for none.
        float bounceUpLimit = 0;
        // How long after it first lands it goes off, as the game's land timer. 0 goes off once it lies still.
        float restSeconds = 0;
        float landedGravity = 1; // The share of its gravity left once that timer runs, as of Dredge's shells.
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
        // Half the width and half the height of the box that meets the map, 0 for most, which meet it as a point.
        float halfWidth = 0;
        float halfHeight = 0;
        // The shooter's own game shows it only once the server's word of it comes; others it spawns itself, at the shot.
        bool serverFirst = false;
        // It runs along the ground the shooter stands on, the way they face, growing by growth for every unit it runs, as Raum's
        // stomp (TgProj_RaumStomp's m_fMaxStepUpAngle and m_fScaleIncreasePerFoot). One that passes through the map keeps
        // the height it started at, as Furia's Pyre Strike.
        bool hugsGround = false;
        float growth = 0;
        // A ground runner goes out as this many elements, fanned this many degrees apart (the mode's Shots Per Fire and the
        // class's m_fProjectileElementFanAngle): Raum's stomp is five crescents.
        int elements = 1;
        float fanDegrees = 0;
        // A bomb goes off when its owner presses the key of this slot, in the air or as the deployable it became where it stuck
        // (the row's SPAWN_DEPLOYABLE_ID): Bomb King's. Both 0 for any other.
        std::uint8_t setOffBySlot = 0;
        int becomes = 0;
        // It sticks where it hits, on a player along with them, and goes off this long after: Vatu's bombs and Yagorath's quills.
        // 0 goes off at once.
        float sticksFor = 0;
        bool operator==(const Ballistics&) const = default;
    };

    // The projectiles one recorded shot stands for, fanned about the vertical and fired one after another, as Vatu's three
    // kunai and his three bombs (TgDevice_Kunai and TgDevice_StickyBombs, whose bursts flash their fire on the first shot
    // only): projectile i is turned (i - count / 2) * degrees, launched i * secondsApart after the shot.
    struct Burst {
        int count = 1;
        float degrees = 0;
        float secondsApart = 0;
        int projectile = 0; // Their row.
    };

    // One stretch of a flight, from start seconds after the launch until the next: thrown from there at this velocity, it falls
    // and is slowed by the air alone.
    struct Leg {
        float start = 0;
        Position from;
        std::array<double, 3> velocity{};
        float gravity = 0;
        float drag = 0;
        bool bounced = false; // It came off a surface there.
    };

    enum class End : std::uint8_t {
        Range,  // Gone at its range or the longest flight, with nothing hit. Its normal faces back along the flight.
        World,  // On a surface of the map.
        Player, // On a player.
        Rest,   // Came to rest and went off after lying there.
        Placed  // Turned into what it becomes where it stuck (Ballistics::becomes), which the recording's lists hold from there on.
    };

    struct Flight {
        std::vector<Leg> legs; // At least one.
        float ends = 0;        // Seconds after launch.
        End end = End::Range;
        std::uint8_t struck = NoStreamPlayer; // Whom it hit, by stream slot, where that is known.
        Position stop;
        std::array<float, 3> normal{0, 0, 1}; // Of what it hit, facing back toward where it came from.
        bool recorded = false;                // The stop came from the recording, not a trace.
        float landed = -1;                    // When a land timer started on the floor or a bomb stuck, -1 for none.
        // Something else set it off where it was: the server's special explosion, as Drogoz's rocket sets off Fire Spit, or its
        // owner (Ballistics::setOffBySlot).
        bool detonated = false;
        // The projectile row the server spawned, from the ring, 0 where it holds no spawn of the shot. A device's script may
        // throw another than its mode's, as Sha Lin's bow throws Crippling Arrow's while it is loaded.
        int projectile = 0;
        // What the server sent with that spawn for the radius of its explosion, which its thrower's talent and cards change
        // (TgProj_Simulated.ApplySpawnParams; ChampionAssets::FireMode::radius). 0 where the ring holds no spawn of its mode.
        float radius = 0;
        // From when on it is seen: one the server spawned shows only once word of that comes, unless it was made to leave the
        // weapon.
        float shows = 0;
    };

    struct State {
        Position at;
        std::array<double, 3> velocity{};
    };

    // Where it is at this many seconds after launch, held at its stop after that.
    State StateAt(const Flight& flight, float since);

    // A map's triangles, found along a segment or a box's way.
    class Collision {
    public:
        // What a triangle stops: shots and whatever else is solid, the light that falls on a character, or both.
        enum Stops : std::uint32_t {
            Shots = 1,
            Light = 2
        };

        // Triangles as three corners each, in engine units, with the Stops of each. Without a list all of them stop shots.
        explicit Collision(std::vector<std::array<float, 9>> triangles, std::span<const std::uint32_t> stops = {});
        struct Hit {
            float fraction = 0;
            std::array<float, 3> normal{};
        };

        std::optional<Hit> Trace(const Position& from, const Position& to, Stops what = Shots) const;
        // The share of the way a box with sides along the axes, halfSize from its centre, goes before it touches the map.
        // What it touches from the start doesn't stop it.
        double SweepBox(const Position& from, const Position& to, double halfSize) const;
        // The same with a size for each axis, and which way what it touched faces.
        std::optional<Hit> SweepBox(const Position& from, const Position& to, const std::array<double, 3>& halfSizes) const;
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
            std::uint32_t stops = Shots;
        };

        // Visits the triangles whose nodes, grown by `reach` along each axis, the segment enters before `nearest`, nearer
        // nodes first. The visitor lowers `nearest` as it finds hits.
        template<typename Visit>
        void Walk(const float (&origin)[3], const float (&direction)[3], const float (&reach)[3], const float& nearest, Visit&& visit) const;
        std::optional<Hit> FindTrace(const Position& from, const Position& to, Stops what) const;
        std::optional<Hit> FindSweep(const Position& from, const Position& to, const std::array<double, 3>& halfSizes) const;

        std::uint64_t id_; // No other map's, by which answers are kept.
        std::vector<Node> nodes_;
        std::vector<Triangle> triangles_;
    };

    // Shots are stopped by what draws solid, so by no leaves, glass or water, which the game's shots mostly pass. What stops
    // a shot in the game isn't read, so a few props stop one that passes them there, and the reverse. Light is stopped by what
    // the engine takes to shade a character (MapLook::Draw::stopsLight), or by the same where only the plain look was read.
    std::shared_ptr<const Collision> CollisionOf(const MapLook::Scene& scene);
    std::shared_ptr<const Collision> CollisionOf(const MapScene::Scene& scene);

    // A player a shot may hit, as an upright capsule around their recorded centre at a moment. Null where they aren't.
    using PlayerAt = std::function<std::optional<Position>(int target, float when)>;
    // A launch at `launchAt`, played out against the map and the targets, which are none when the recording says who was hit.
    Flight Simulate(const Position& from, const std::array<double, 3>& velocity, const Ballistics& ballistics, float launchAt, const Collision* world, std::span<const int> targets, const PlayerAt& playerAt);
    // The longest a flight is followed, past any weapon's range at its speed and as long as Strix's flare burns.
    constexpr float LongestFlight = 7;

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
    // What the game's camera behind a player can't pass (MapLook::Scene::cameraStops and switchedWalls), and what is drawn
    // where only the plain look was read.
    struct CameraWalls {
        // One of MapLook::Scene::switchedWalls.
        struct Switched {
            std::string level;
            std::size_t exportIndex = 0;
            int gate = -1, team = 0;
            Collision collision;
        };

        std::shared_ptr<const Collision> always;
        std::vector<Switched> switched;
    };

    // Null until built. Any thread.
    std::shared_ptr<const CameraWalls> CameraCollision();

    // One shot to follow: everything the background thread needs, so nothing points into the view.
    struct Shot {
        std::shared_ptr<const Streams> streams; // Kept alive while worked on.
        // Stream slot. Without one it is a projectile the server spawned that the recording has no shot of, as a turret's: its
        // index is among Streams::Projectiles(), which say all else of its flight but the ballistics.
        std::uint8_t shooter = NoStreamPlayer;
        std::size_t index = 0; // In the shooter's shots.
        Position start, aimEnd;
        Ballistics ballistics;
        std::array<int, StreamPlayers> teams{}; // By stream slot, -1 for none.
        // How far the recording reaches. A shot whose flight could outlast it is worked out again as it grows.
        float recordedUntil = 0;
        // Which projectile of the shot's burst this is, its aim end already turned for it.
        int burstIndex = 0;
        Burst burst;
        float lead = 0; // How long before its record the shot shows (ActionsLead). A flight's seconds count from there.
        // By the player who recorded it, whose own game found what it hit before word of that came from the server.
        bool recorders = false;
        // A projectile the server spawned shows from the moment word of it came, where it had got to by then, as in the game.
        // Else it leaves the weapon at the shot and catches up with that.
        bool asSent = false;
    };

    // The flight once worked out, else null and asks for it. A flight found before the map was ready is
    // worked out again once it is. Presentation thread.
    std::shared_ptr<const Flight> Find(const Shot& shot);

    // A deployable's actor as the recording has it at a moment, or first after that: a list can name one before its actor
    // reaches the recording player's game. Null where that never came.
    const PieceRecord* ActorOf(const Streams& streams, std::int32_t id, float at);
    // When the owner of a bomb that one of the recording's lists names set it off, if by a moment: their first press of
    // that slot's key (Ballistics::setOffBySlot) since it stuck.
    std::optional<float> SetOffAt(const Streams& streams, const ListIndexRecord& list, const DeployableRecord& bomb, std::uint8_t slot, float until);
    // Forgets every flight and the map.
    void Release();
} // namespace MatchLedger::ShotFlight
