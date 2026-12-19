#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include <vector>

// The game's Wwise sound packages (.pck) and the banks in them (version 120, Wwise 2016.2), read as far as playing
// their events needs: what an event does, the sounds and containers it plays with their mix properties, the
// distance and game-parameter curves, the buses they mix through, and where each medium lies in the package. For the
// browser viewer, which plays them itself.
namespace MatchLedger::WwiseBank {

    enum class Kind : std::uint8_t {
        Sound = 2,
        Action = 3,
        Event = 4,
        RandomSequence = 5,
        Switch = 6,
        ActorMixer = 7,
        Bus = 8,
        Layer = 9,
        Attenuation = 14,
        EffectShareSet = 18,
        Effect = 19,
        AuxiliaryBus = 20,
    };

    // Where a medium's bytes lie in its package file.
    struct Medium {
        std::uint64_t offset = 0;
        std::uint32_t size = 0;
    };

    // A property and its random range, both added on top of the parents' (dB, cents, filter 0 to 100).
    struct Ranged {
        float value = 0.0f;
        float min = 0.0f;
        float max = 0.0f;
    };

    struct CurvePoint {
        float x = 0.0f;
        float y = 0.0f;
        std::uint32_t shape = 4; // AkCurveInterpolation; 4 linear, 9 constant.
    };

    struct Curve {
        static constexpr float Silent = -200.0f; // dB.

        // 0 as stored; 2 a volume, stored as its way from full (0) to silent (-1) or to a boost (above 0).
        std::uint8_t scaling = 0;
        std::vector<CurvePoint> points;

        // The curve's value in its own unit: dB for a volume, 0 to 100 for a filter, cents for a pitch.
        float At(float x) const;

    private:
        float Stored(float x) const;
    };

    // AkRTPC_ParameterID: what a game parameter's curve changes.
    enum class Param : std::uint8_t {
        Volume = 0,
        Pitch = 2,
        LowPass = 3,
        HighPass = 4,
        BusVolume = 5,
        MakeUpGain = 7,
    };

    // A curve driven by a game parameter.
    struct Rtpc {
        std::uint32_t parameter = 0;
        Param param = Param::Volume;
        Curve curve;
    };

    struct PlaylistItem {
        std::uint32_t node = 0;
        std::int32_t weight = 0;
    };

    struct SwitchCase {
        std::uint32_t state = 0;
        std::vector<std::uint32_t> nodes;
    };

    // A blend container's layer: its children fade in and out along their curves (linear gain, 0 to 1) as the
    // layer's game parameter moves, and its own curves apply to them as well.
    struct Layer {
        std::uint32_t crossfade = 0; // Game parameter, 0 for none.
        std::vector<Rtpc> rtpcs;
        std::vector<std::pair<std::uint32_t, Curve>> children;
    };

    // A sound, container or actor-mixer.
    struct Node {
        Kind kind = Kind::Sound;
        std::uint32_t parent = 0;
        std::uint32_t bus = 0; // Set where this node routes its sounds to a bus of its own instead of its parent's.
        std::vector<Rtpc> rtpcs;
        Ranged volume;
        Ranged pitch;
        Ranged lowPass;
        Ranged highPass;
        float makeUpGain = 0.0f;
        float initialDelay = 0.0f; // Seconds.
        std::int32_t loop = 1;     // Plays; 0 loops until stopped.
        bool positioningSet = false;
        bool threeD = false;
        std::uint32_t attenuation = 0;
        std::uint16_t maxInstances = 0; // 0 for no limit.

        // Sound.
        std::uint32_t medium = 0;
        std::uint8_t streamType = 0; // 0 in the bank, 1 prefetched, 2 streamed.

        // Containers.
        std::vector<std::uint32_t> children;

        // Random and sequence containers.
        std::uint16_t loopCount = 1;
        float transitionTime = 0.0f; // Seconds.
        std::uint16_t avoidRepeat = 0;
        std::uint8_t transitionMode = 0;
        std::uint8_t randomMode = 0; // 0 normal, 1 shuffle.
        std::uint8_t mode = 0;       // 0 random, 1 sequence.
        bool continuous = false;
        bool global = false;
        bool resetPlaylist = false;
        std::vector<PlaylistItem> playlist;

        // Switch containers.
        bool byState = false;
        std::uint32_t switchGroup = 0;
        std::uint32_t defaultState = 0;
        std::vector<SwitchCase> cases;

        // Blend containers.
        std::vector<Layer> layers;
    };

    // A bus another bus or sound ducks while anything plays through it.
    struct Duck {
        std::uint32_t bus = 0;
        float volume = 0.0f;  // dB.
        float fadeOut = 0.0f; // Seconds to reach the duck.
        float fadeIn = 0.0f;  // Seconds back to full.
    };

    struct Bus {
        std::uint32_t parent = 0;
        float volume = 0.0f; // dB, its voice and bus volumes together.
        std::uint16_t maxInstances = 0;
        std::vector<Rtpc> rtpcs;
        std::vector<Duck> ducks;
    };

    // A game parameter's value until the game sets one, or what the engine binds it to.
    struct Parameter {
        float value = 0.0f;
        std::uint8_t builtIn = 0; // AkBuiltInParam; 1 the distance to the listener.
    };

    struct Action {
        std::uint16_t type = 0;
        std::uint32_t target = 0;
        Ranged delay; // Seconds.
        Ranged fade;  // Seconds, a stop's fade out or a play's fade in.
        std::uint32_t group = 0;
        std::uint32_t state = 0;
        float value = 0.0f;
        std::uint8_t valueMeaning = 0; // Set actions: 0 default, 1 absolute, 2 relative.
    };

    struct Attenuation {
        // Indices into curves, -1 for none: dry volume, game wet, user wet, low pass, high pass, spread, focus.
        std::array<std::int8_t, 7> use{-1, -1, -1, -1, -1, -1, -1};
        std::vector<Curve> curves;

        float MaxDistance() const;
    };

    struct Bank {
        std::uint32_t id = 0;
        std::unordered_map<std::uint32_t, Node> nodes;
        std::unordered_map<std::uint32_t, Action> actions;
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> events;
        std::unordered_map<std::uint32_t, Attenuation> attenuations;
        std::unordered_map<std::uint32_t, Medium> media;
        std::unordered_map<std::uint32_t, Bus> buses;
        // The project's settings, in the Init bank only. A parameter a level meter on a bus drives starts at the
        // meter's floor, as with nothing playing through that bus, rather than at its default.
        std::unordered_map<std::uint32_t, Parameter> parameters;
        float volumeThreshold = Curve::Silent; // dB; quieter voices go virtual.
        std::uint32_t objects = 0;
        std::uint32_t unread = 0; // Objects of the kinds above that didn't parse to their exact size.
    };

    struct Package {
        std::vector<Bank> banks;
        std::unordered_map<std::uint32_t, Medium> streamed;
    };

    std::optional<Package> ReadPackage(const std::filesystem::path& path);

} // namespace MatchLedger::WwiseBank
