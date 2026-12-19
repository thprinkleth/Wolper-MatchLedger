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
    // A one-off that loops for ever, as a few impacts' glows do, is cut off here, and so is a particle that would live longer.
    inline constexpr float LongestEffect = 2.0f;
    inline constexpr float LongestParticle = 5.0f;
    inline constexpr int LifeIntegralSteps = 32;
    inline constexpr int MostBeamPieces = 48;
    // "decal:<width>|<height>|<everyone>|<owner>|<friendly>|<enemy>", as InternDecal writes it.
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

    inline Vec3 VectorAt(const Curve& curve, float time, float random, Vec3 otherwise) {
        if (!curve.Present()) return otherwise;
        float out[3]{};
        curve.At(time, random, out);
        return curve.width == 3 ? Vec3{out[0], out[1], out[2]} : Vec3{out[0], out[0], out[0]};
    }

    inline float FloatAt(const Curve& curve, float time, float random, float otherwise) {
        if (!curve.Present()) return otherwise;
        float out[3]{};
        curve.At(time, random, out);
        return out[0];
    }

    // As the engine's rotation matrix turns a vector (FRotationMatrix): roll about x, then pitch, which lifts x toward
    // z, then yaw. Turns of roll, pitch and yaw in x, y and z.
    inline Vec3 Turn(Vec3 v, Vec3 turns) {
        const float rx = turns.x * Tau;
        const float ry = turns.y * Tau;
        const float rz = turns.z * Tau;
        const float cr = std::cos(rx);
        const float sr = std::sin(rx);
        const float cp = std::cos(ry);
        const float sp = std::sin(ry);
        const float cy = std::cos(rz);
        const float sy = std::sin(rz);
        const Vec3 x{cp * cy, cp * sy, sp};
        const Vec3 y{sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
        const Vec3 z{-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
        return x * v.x + y * v.y + z * v.z;
    }

    struct Files {
        std::string package; // The system's own.
        Json system;
        std::vector<std::vector<std::uint8_t>> payloads;
        std::map<std::string, std::vector<std::uint8_t>> meshes; // By the system's lowercase mesh name.
        std::map<std::string, Tint> tints;                       // By lowercase material name, for those that have one.
        // A particle parameter distribution's constant, by its lowercase path: 1 value for a float, 3 for a vector.
        std::map<std::string, std::vector<float>> parameters;
        std::set<std::string> givenParameters; // Of those, the paths whose parameter the caller set.
    };

    struct DecalFiles {
        float width = 0;
        float height = 0;
        struct Variant {
            std::uint8_t channels = 0;
            std::string material;
            std::vector<std::uint8_t> png;
            bool mirrored = false;
            bool additive = false;
            Tint tint{1, 1, 1};
        };

        std::vector<Variant> variants;
    };

    // The highest value a curve reaches, for how long its particles can live.
    inline float Highest(const Curve& curve, float otherwise) {
        if (!curve.Present()) return otherwise;
        return *std::max_element(curve.values.begin(), curve.values.end());
    }

    inline float LongestLife(const Emitter& emitter) {
        return emitter.endless ? LongestParticle : (std::min)(Highest(emitter.lifetime, 1.0f), LongestParticle);
    }

    // An endless particle of an effect that is stopped at a known time lives until then.
    inline bool LivesUntilStopped(const Emitter& emitter, const Placement& placement) {
        return emitter.endless && placement.activeFor < 1e8f;
    }

    // What an emitter waits before a loop: its own delay and the system's, which the game adds to it for each effect
    // (FParticleEmitterInstance::SetupEmitterDuration takes the component's EmitterDelay with the required module's).
    inline float LoopDelay(const Emitter& emitter, float systemDelay) {
        return emitter.delay + systemDelay;
    }

    inline float LoopStart(const Emitter& emitter, int loop, float systemDelay) {
        const float duration = (std::max)(emitter.duration, 0.01f);
        const float delay = LoopDelay(emitter, systemDelay);
        return emitter.delayFirstLoopOnly ? delay + loop * duration : loop * (duration + delay) + delay;
    }

    // When an emitter stops making particles by itself, or never.
    inline float SpawnEnd(const Emitter& emitter, float systemDelay) {
        return emitter.loops > 0 ? LoopStart(emitter, emitter.loops - 1, systemDelay) + (std::max)(emitter.duration, 0.01f) : 1e9f;
    }

    // When an emitter last makes a particle, by itself or for another's that it answers, or never.
    inline float LastSpawn(const System& system, const Emitter& emitter, float systemDelay) {
        float last = SpawnEnd(emitter, systemDelay);
        for (const Emitter::Answered& answered : emitter.answers)
            for (const Emitter& other : system.emitters) {
                const bool raised = std::any_of(other.raises.begin(), other.raises.end(), [&answered](const Emitter::Raised& each) { return each.event == answered.event && each.moment == answered.moment; });
                if (raised) last = (std::max)(last, SpawnEnd(other, systemDelay) + (answered.moment != Emitter::Moment::Birth ? LongestLife(other) : 0.0f));
            }
        return last;
    }

    std::optional<Files> ReadFiles(const Call& call, const std::string& asked, int particleLodBias);
    std::vector<std::string> MaterialNamesIn(const Files& files);
    std::shared_ptr<const System> Parse(const Files& files, const std::shared_ptr<const EffectLook::Fetched>& startup, const Limits& limits);
    std::optional<DecalFiles> ReadDecal(const Call& call, const std::string& name);
    std::shared_ptr<const System> BuildDecal(const DecalFiles& files);

} // namespace MatchLedger::Effects::Detail
