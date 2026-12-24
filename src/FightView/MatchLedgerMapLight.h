#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"

namespace MatchLedger::ShotFlight {
    class Collision;
}

// How a map lights what moves in it, as the game's light environments work it out: the map's baked light volume
// around a place, the lights the map composites into light environments and the world's settings for characters,
// brought down to one light from one direction and nine harmonics per colour for the rest. Read from the player's
// own game files and held in memory only. Everything is in the game's axes and units, in linear light.
namespace MatchLedger::MapLight {
    // What the game's character shader takes. The harmonics are its seven registers: the first band per colour, then
    // bands two and three of red, green and blue.
    struct Light {
        std::array<float, 3> toLight{0, 0, 1}, color{};
        std::array<std::array<float, 4>, 7> harmonics{};
        // The shadow a character casts, as its light environment's shadow light: where that light stands from it,
        // never lower than the engine lets it, and what share of each colour is left where the shadow falls.
        std::array<float, 3> toShadowLight{0, 0, 1}, shadow{1, 1, 1};
        bool operator==(const Light&) const = default;
    };

    // For a shader: what the harmonics light a surface with that faces along a normal in the game's axes.
    inline constexpr char SurroundingHlsl[] = R"(
float3 Surrounding(float4 harmonics[7], float3 n) {
    const float4 first = float4(-1.023328 * n.y, 1.023328 * n.z, -1.023328 * n.x, 0.858085 * n.x * n.y);
    const float4 second = float4(-0.858085 * n.y * n.z, 0.247708 * (3 * n.z * n.z - 1), -0.858085 * n.x * n.z, 0.429043 * (n.x * n.x - n.y * n.y));
    return max(0, harmonics[0].rgb * 0.886228 + float3(dot(harmonics[1], first) + dot(harmonics[2], second), dot(harmonics[3], first) + dot(harmonics[4], second), dot(harmonics[5], first) + dot(harmonics[6], second)));
}
)";

    // The same everywhere, for a map whose light can't be read or hasn't been yet.
    Light Plain();

    // `share` of the way from one light to the other, coming from between the two directions, nearer the stronger's.
    Light Between(const Light& from, const Light& to, float share);

    // What a light environment lights with instead of the harmonics when the game's SHSecondaryLighting is off: a sky
    // light, its upper colour taken from them first and its lower colour from what that leaves.
    struct SkyLight {
        std::array<float, 3> upper{}, lower{};
    };

    SkyLight SkyLightOf(const Light& light);

    enum class Receiver : std::uint8_t {
        Character,     // A pawn, with what it holds and rides: the world's character settings apply.
        Placed,        // A deployable: the same lights without those settings.
        Thrown,        // A projectile, which has no light environment: the composited lights alone.
        ThrownUnderSky // The same with the game's DynamicLights off, which leaves it the sky lights.
    };

    class Field {
    public:
        struct Sample {
            std::array<float, 3> where{};
            float radius = 0;
            std::array<float, 3> indirectFrom{}, indirect{}, environmentFrom{}, environment{}, ambient{};
            bool shadowed = true; // From the map's dominant lights, which picks the world's settings for a character.
        };

        struct Sun {
            std::array<float, 3> toLight{}, color{};
            bool castsShadows = false; // The game traces from a character towards it; otherwise it shines everywhere.
            std::vector<float> seen;   // Per sample, how much of it reaches there. Empty until worked out.
            bool traced = false;       // The map's surfaces can tell where it shines, which they can't for a map that seems to block it everywhere.
        };

        struct Sky {
            std::array<float, 3> upper{}, lower{};
        };

        // A lamp or spotlight placed in the map, which lights what stands in its reach, through walls as well.
        struct Lamp {
            std::array<float, 3> where{}, along{}, color{};
            float radius = 0, falloff = 2;
            float innerCosine = 1, outerCosine = -2; // Of a spotlight's cone. Below -1 for a lamp that shines all round.
        };

        struct Settings {
            float litBrightness = 1, litContrast = 1, shadowedBrightness = 1, shadowedContrast = 1, lightingContrast = 1.5f;
            std::array<float, 3> environment{}; // Where no sample reaches.
        };

        Field(std::vector<Sample> samples, std::vector<Sun> suns, std::vector<Sky> skies, std::vector<Lamp> lamps, const Settings& settings);

        // A pure function of the place, and continuous in it: samples fade out towards their reach, the way out of the
        // last of them is spread over the end of its reach, and a character's light is taken from its middle down to its feet.
        // Given how much of each sun reaches the place itself (SunsSeenFrom), a character or placed piece takes that, as the
        // game's light environment looks from the pawn, instead of the samples' view: a sample by a wall can be in shade where
        // the champion isn't.
        static constexpr std::size_t MostSuns = 4;
        using SunsSeen = std::array<float, MostSuns>;
        [[nodiscard]] Light At(const std::array<float, 3>& where, Receiver receiver, const SunsSeen* seenHere = nullptr) const;
        // Nothing while no sun's shadow could be traced, as before WithShadows or where the map seems to block every sun.
        [[nodiscard]] std::optional<SunsSeen> SunsSeenFrom(const ShotFlight::Collision& world, const std::array<float, 3>& where) const;
        // Whether any sun's reach is still to be worked out, which needs the map's surfaces.
        [[nodiscard]] bool WantsShadows() const;
        // The same field with each shadow-casting sun traced from every sample against the map.
        [[nodiscard]] std::shared_ptr<const Field> WithShadows(const ShotFlight::Collision& world) const;

        [[nodiscard]] std::size_t Samples() const {
            return samples_.size();
        }

        [[nodiscard]] const Sample& SampleAt(std::size_t index) const {
            return samples_[index];
        }

        [[nodiscard]] const std::vector<Sun>& Suns() const {
            return suns_;
        }

        [[nodiscard]] const std::vector<Sky>& Skies() const {
            return skies_;
        }

        [[nodiscard]] const std::vector<Lamp>& Lamps() const {
            return lamps_;
        }

        [[nodiscard]] const Settings& World() const {
            return settings_;
        }

        [[nodiscard]] std::size_t Bytes() const;

    private:
        template<typename Visit>
        void Near(const std::array<float, 3>& where, Visit&& visit) const;

        std::vector<Sample> samples_;
        // Per sample, its indirect and environment light as nine harmonics per colour, worked out once.
        std::vector<std::array<std::array<float, 9>, 3>> directional_;
        std::vector<Sun> suns_;
        std::vector<Sky> skies_;
        std::vector<Lamp> lamps_;
        Settings settings_;
        // Samples by the cells they reach into, sorted by cell. Each grid's cells are twice as wide as the one before,
        // and a sample sits in the first grid whose cells are at least half its reach, so it spans a few cells at most.
        struct Grid {
            float cellSize = 0;
            std::vector<std::pair<std::uint64_t, std::uint32_t>> cells;
        };

        std::vector<Grid> grids_;
    };

    struct Result {
        std::shared_ptr<const Field> field; // Null while loading and after a failure.
        std::string error;
    };

    // Starts loading unless this map is already wanted. Safe on any thread.
    void Request(const std::string& map);
    // The field once read. Given the same map's solid surfaces, its suns' shadows are traced in the background
    // once, and a later read has them.
    Result Read(const std::shared_ptr<const ShotFlight::Collision>& world = nullptr);
    void Release();
    // A whole load on this thread with the tool's answers given, without shadows. Exposed for offline tests.
    Result Load(const GameFiles::Call& call, const std::string& map);
} // namespace MatchLedger::MapLight
