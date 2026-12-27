#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerEffects.h"

namespace MatchLedger::Effects::Detail {

    using Json = nlohmann::json;
    using GameFiles::Call;
    using Tint = std::array<float, 3>;

    inline constexpr float Tau = 6.2831853f;
    // Seconds that a one-off nothing ever stops goes on for: its emitters that loop for ever, as a few impacts' glows do,
    // spawn this long, and its particles that never die live this long.
    inline constexpr float EndlessSpawning = 2.0f;
    inline constexpr float EndlessLife = 5.0f;
    inline constexpr float Never = 1e9f;
    // The time between two frames of the game: a fast PC's, as a recording doesn't hold the match's.
    inline constexpr float GameFrame = 0.001f;
    // The same for what hangs before the eye. Only so long a frame shows it as it is meant to be: the red along the edge that
    // a hit came from is a thin line at a fast PC's frames.
    inline constexpr float LensFrame = 1.0f / 60;
    inline constexpr int LifeIntegralSteps = 32;
    inline constexpr int MostBeamPieces = 64;
    inline constexpr int MostBeams = 16; // Alive at once in an emitter.
    // Starts what a decal is interned as (DecalName).
    inline constexpr std::string_view DecalPrefix = "decal:";

    inline Vec3 operator+(Vec3 a, Vec3 b) {
        return {a.x + b.x, a.y + b.y, a.z + b.z};
    }

    inline Vec3 operator-(Vec3 a, Vec3 b) {
        return {a.x - b.x, a.y - b.y, a.z - b.z};
    }

    inline Vec3 operator*(Vec3 a, float s) {
        return {a.x * s, a.y * s, a.z * s};
    }

    inline float Dot(Vec3 a, Vec3 b) {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }

    inline float Length(Vec3 a) {
        return std::sqrt(Dot(a, a));
    }

    inline Vec3 Times(Vec3 a, Vec3 b) {
        return {a.x * b.x, a.y * b.y, a.z * b.z};
    }

    // The middle of a random curve's ranges.
    inline constexpr Numbers Middle{0.5f, 0.5f, 0.5f};

    inline Vec3 VectorAt(const Curve& curve, float time, Vec3 otherwise, const Numbers& numbers = Middle) {
        if (!curve.Present()) return otherwise;
        float out[3]{};
        if (curve.Constant())
            std::copy(curve.values.begin(), curve.values.end(), out);
        else
            curve.At(time, numbers, out);
        return curve.width == 3 ? Vec3{out[0], out[1], out[2]} : Vec3{out[0], out[0], out[0]};
    }

    inline float FloatAt(const Curve& curve, float time, float otherwise, const Numbers& numbers = Middle) {
        if (!curve.Present()) return otherwise;
        if (curve.Constant()) return curve.values.front();
        float out[3]{};
        curve.At(time, numbers, out);
        return out[0];
    }

    // Turns vectors as the engine's rotation matrix does (FRotationMatrix): roll about x, then pitch, which lifts x toward
    // z, then yaw. Turns of roll, pitch and yaw in x, y and z.
    class Turn {
    public:
        explicit Turn(Vec3 turns) {
            const float rx = turns.x * Tau;
            const float ry = turns.y * Tau;
            const float rz = turns.z * Tau;
            const float cr = std::cos(rx);
            const float sr = std::sin(rx);
            const float cp = std::cos(ry);
            const float sp = std::sin(ry);
            const float cy = std::cos(rz);
            const float sy = std::sin(rz);
            x_ = {cp * cy, cp * sy, sp};
            y_ = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
            z_ = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
        }

        Vec3 operator()(Vec3 v) const {
            return x_ * v.x + y_ * v.y + z_ * v.z;
        }

    private:
        Vec3 x_, y_, z_;
    };

    struct Files {
        std::string package; // The system's own.
        Json system;
        std::vector<std::vector<std::uint8_t>> payloads;
        std::map<std::string, std::vector<std::uint8_t>> meshes; // By the system's lowercase mesh name.
        std::map<std::string, Tint> tints;                       // By lowercase material name, for those that have one.
        // A particle parameter distribution's constant, by its lowercase path: 1 value for a float, 3 for a vector.
        std::map<std::string, std::vector<float>> parameters;
        std::set<std::string> givenParameters; // Of those, the paths whose parameter the caller set.
        std::map<std::string, Fed> fed;        // How each takes its parameter, on its first axis, by the same.
        std::map<std::string, Curve> unbaked;  // What the other distributions without a table give, by the same.
    };

    struct DecalFiles {
        Decal decal;
        std::string package;                    // One its materials lie in.
        std::vector<EffectLook::Wanted> wanted; // Its material for each Relation.
        std::shared_ptr<const EffectLook::Fetched> startup;
    };

    // Newest first, so the oldest of a long-lived emitter go. The game's own room for an emitter's vertices
    // (MaxParticleVertexMemory) ends a little above.
    inline constexpr int MostPerEmitter = 480;

    // The most seconds an emitter's modules give a particle to live, 0 where it never dies.
    inline float MostLifetime(const Emitter& emitter) {
        float life = 0;
        for (const Curve& lifetime : emitter.lifetimes)
            life += *std::max_element(lifetime.values.begin(), lifetime.values.end());
        return life;
    }

    inline float LongestLife(const Emitter& emitter) {
        return emitter.endless ? EndlessLife : MostLifetime(emitter);
    }

    // An endless particle of an effect that is stopped at a known time lives until then.
    inline bool LivesUntilStopped(const Emitter& emitter, const Placement& placement) {
        return emitter.endless && placement.activeFor < PlaysOut;
    }

    // When an emitter has made its last particle whatever its loops say.
    inline float StopsAt(const Emitter& emitter, const Placement& placement) {
        return placement.activeFor >= PlaysOut && emitter.loops <= 0 ? EndlessSpawning : placement.activeFor;
    }

    // The latest an emitter stops making particles by itself, or Never. Before each loop it waits its own delay and the
    // system's, which the game adds to it for each effect (FParticleEmitterInstance::SetupEmitterDuration).
    inline float SpawnEnd(const Emitter& emitter, float systemDelay) {
        if (emitter.loops <= 0) return Never;
        const float loops = static_cast<float>(emitter.loops);
        return (emitter.delay + systemDelay) * (emitter.delayFirstLoopOnly ? 1 : loops) + emitter.duration * loops;
    }

    // Whether something that happens to the emitter's particles is what another answers.
    inline bool Raises(const Emitter& emitter, const Emitter::Answered& answered) {
        return std::any_of(emitter.raises.begin(), emitter.raises.end(), [&answered](const Emitter::Raised& each) { return each.event == answered.event && each.moment == answered.moment; });
    }

    // How many events may follow from one another, as the bubbles where the drops of a pool land that bubbles let fall: more
    // than any of the game's do.
    inline constexpr int MostInAChain = 4;

    // The latest an emitter makes a particle, by itself or for another's that it answers, or Never.
    inline float LastSpawn(const System& system, const Emitter& emitter, float systemDelay, int chained = 0) {
        float last = SpawnEnd(emitter, systemDelay);
        if (chained == MostInAChain) return last;
        for (const Emitter::Answered& answered : emitter.answers)
            for (const Emitter& other : system.emitters)
                if (&other != &emitter && Raises(other, answered)) last = (std::max)(last, LastSpawn(system, other, systemDelay, chained + 1) + (answered.moment != Emitter::Moment::Birth ? LongestLife(other) : 0.0f));
        return last;
    }

    // How long an emitter of an effect that nothing ever stops makes particles.
    inline float OneOffSpawning(const System& system, const Emitter& emitter, float systemDelay) {
        const float last = LastSpawn(system, emitter, systemDelay);
        return last < Never ? last : EndlessSpawning;
    }

    std::optional<Files> ReadFiles(const Call& call, const std::string& asked, int particleLodBias);
    std::vector<std::string> MaterialNamesIn(const Files& files);
    std::shared_ptr<const System> Parse(const Files& files, const std::shared_ptr<const EffectLook::Fetched>& startup, const Limits& limits);

    // ---- Defined in MatchLedgerDecalsLoad.cpp ----
    // "decal:" and every field of it, which ReadDecal takes apart again.
    std::string DecalName(const Decal& decal);
    std::optional<DecalFiles> ReadDecal(const Call& call, const std::string& name, int materialQuality);
    std::shared_ptr<const System> BuildDecal(const DecalFiles& files, const Limits& limits);

} // namespace MatchLedger::Effects::Detail
