#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include "Model/MatchLedgerStreams.h"

// The part of a map's Kismet that moves and hides its InterpActors, as Bazaar's gates that sink for their own team, Ice
// Mines' doors that open for the payload and the shooting range's targets, with the Matinee tracks that move them, and
// that takes away and puts back the invisible walls in such doors. Read from the map's persistent package and the levels
// it streams in, and played over a recorded match from what the recording knows: where each player stood, the payload and
// the capture points.
namespace MatchLedger::MapScript {
    using Vector = std::array<float, 3>;

    // The engine's FInterpCurveVector.
    struct Curve {
        enum class Mode : std::uint8_t {
            Linear,
            Curve,
            Constant
        };

        struct Key {
            float in = 0;
            Vector out{}, arrive{}, leave{};
            Mode mode = Mode::Curve;
        };

        std::vector<Key> keys;
        [[nodiscard]] Vector At(float time, const Vector& otherwise) const;
    };

    // An InterpTrackMove: where its group's actor stands at a moment of the Matinee, in the world or from where it stood.
    struct Move {
        Curve position;
        Curve rotation; // Degrees: roll, pitch, yaw.
        bool relative = false;
    };

    struct Matinee {
        float length = 0;
        std::vector<std::pair<std::string, Move>> groups; // By the group's name, lower case.
    };

    // An actor the script moves or hides, as it stands in its level.
    struct Actor {
        std::string level; // The level package's name, lower case.
        std::size_t exportIndex = 0;
        Vector location{};
        std::array<std::int32_t, 3> rotation{}; // Pitch, yaw and roll, 65536 to a turn.
        bool hidden = false;
        std::vector<std::pair<int, int>> moves; // The interps that move it, by op, and their Matinee's group.
    };

    // A blocking volume the script takes away and puts back. It stands as the level begins.
    struct Wall {
        std::string level; // The level package's name, lower case.
        std::size_t exportIndex = 0;
    };

    enum class Kind : std::uint8_t {
        Other, // Passes its first output on.
        Condition, // Unknown condition: goes nowhere.
        LevelLoaded,
        Touch,
        BotSpawned,
        BotDied,
        ObjectiveActive,
        GatesOpen,
        GatesShut,
        RemoteEvent,
        ActivateRemoteEvent,
        Interp,
        ToggleHidden,
        Toggle,
        ChangeCollision,
        Gate,
        Delay,
        SetBool,
        SetInt,
        AddInt,
        SubtractInt,
        CompareInt,
        CompareBool,
        TaskForceNumber,
        Spectating
    };

    struct Link {
        int op = -1;
        int input = 0;
        float delay = 0;
    };

    struct Output {
        std::string name; // Lower case.
        std::vector<Link> links;
        float delay = 0;
    };

    struct VariableLink {
        std::string name; // Lower case.
        std::vector<int> variables;
    };

    struct Op {
        Kind kind = Kind::Other;
        std::vector<std::string> inputs; // Lower case.
        std::vector<Output> outputs;
        std::vector<VariableLink> variables;
        std::vector<int> events; // A toggle's events, by op.
        // What a toggle or a change of collision switches, in Script::walls, and whether the latter makes them stop a player.
        std::vector<int> walls;
        bool solid = false;
        bool enabled = true;
        int maxTriggers = 1; // 0 for no end.
        float retrigger = 0;
        // A touch's trigger: a cylinder this wide and half as high as its height, round its middle. Game units.
        Vector at{};
        float radius = 0, height = 0;
        int team = 0;     // The task force of a bot event's factory.
        int point = -1;   // An objective event's capture point, in the persistent level's order.
        std::string name; // A remote event's, or the one an ActivateRemoteEvent fires.
        int matinee = -1;
        float playRate = 1, startAt = 0, duration = 1;
        bool looping = false, startsThere = false, open = true;
        int autoClose = 0;
        int valueA = 0, valueB = 0; // What a comparison or sum takes for an unlinked side; a SetBool's own value in A.
    };

    struct Variable {
        enum class Type : std::uint8_t {
            Object,
            Int,
            Bool,
            Float,
            Named,
            Other
        };

        Type type = Type::Other;
        int number = 0; // An int's or a bool's.
        float real = 0;
        int actor = -1;   // An object's, in Script::actors.
        int target = -1;  // A named variable's.
    };

    struct Script {
        std::vector<Actor> actors;
        std::vector<Wall> walls;
        std::vector<Matinee> matinees;
        std::vector<Op> ops;
        std::vector<Variable> variables;

        [[nodiscard]] bool Empty() const {
            return actors.empty() && walls.empty();
        }
    };

    // Reads the map once, in the background. Null until it is read.
    void Request(const std::string& map);
    std::shared_ptr<const Script> Get(const std::string& map);
    // Blocking, for tests.
    Script Read(const std::string& map);

    // What the recording says happened that the script hears of.
    struct Pawn {
        int team = 0; // 1 or 2.
        std::span<const TrackRecord> track;
    };

    struct Facts {
        std::vector<Pawn> pawns;
        std::span<const ObjectiveRecord> objective;
        float end = 0; // The recording's last moment.
    };

    // Each change a Matinee went through, each time an actor was hidden or shown and each time a wall was taken away or put
    // back, as the script played.
    struct Played {
        struct Run {
            float at = 0, position = 0, speed = 0; // Speed in Matinee seconds a second, negative backwards, 0 when stopped.
        };

        using Switches = std::vector<std::pair<float, bool>>;

        // By op, empty for one never played, then by actor and by wall.
        std::vector<std::vector<Run>> runs;
        std::vector<Switches> hidden;
        std::vector<Switches> stands;
    };

    Played Play(const Script& script, const Facts& facts);
    // Whether one of the script's walls stands at a moment.
    bool StandsAt(const Played& played, std::size_t wall, float clock);

    // An actor as it stands at a moment: hidden, or moved by a matrix that takes it from where its level puts it to
    // where the script has it, in game units (rows of x, y and z, the fourth column the move).
    struct Pose {
        int actor = 0;
        bool hidden = false;
        std::array<float, 12> moved{};
    };

    // One for each of the script's actors, in order.
    void PosesAt(const Script& script, const Played& played, float clock, std::vector<Pose>& out);
} // namespace MatchLedger::MapScript
