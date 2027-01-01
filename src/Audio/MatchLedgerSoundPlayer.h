#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include "Model/MatchLedgerModel.h"

// Plays recorded match sounds through the game's Wwise engine on dedicated emitters heard by
// listener 1 (separate from the game's listener 0). Presentation thread unless noted otherwise.
namespace MatchLedger::SoundPlayer {

    // Camera ear in engine units; forward and up must be unit length and orthogonal.
    struct Listener {
        Position eye;
        Position forward{1, 0, 0};
        Position up{0, 0, 1};
    };

    // Controls whose sounds may start and which player's perspective is heard.
    struct Hearing {
        std::uint32_t players = ~0u;
        bool unattributed = true;
        std::uint8_t eyes = NoStreamPlayer;
        std::uint8_t recorder = NoStreamPlayer;
    };

    constexpr float DefaultVolume = 0.7f;

    // Advances sound playback for the active view; gain scales the user volume for view fades.
    void Play(const Streams& streams, const void* identity, double clock, bool running, const Listener& listener, const Hearing& hearing, bool loadBanks, float gain = 1.0f);

    // Starts resolving a player's Top Play intro voice line (and loading its bank when loadBanks is true).
    void PrepareVoice(int profile, int skin, int voicePref, bool loadBanks);

    // Plays the player's Top Play intro voice line once per non-zero token once resolved and banked.
    // Returns true once the voice event has been posted for this token.
    bool PlayVoice(std::uint64_t token, int profile, int skin, int voicePref, bool loadBanks, float gain = 1.0f);

    // Stops any active intro voice line (matching token when non-zero) and releases its bank hold.
    void StopVoice(std::uint64_t token = 0);

    // Stops idle playback, releases idle emitters, restores ducked game audio, and tracks drafts.
    void OnPresent();

    // Ducks listener 0 (the game's own audio) while a view plays in its place (0 silent, 1 untouched).
    void SetGameLevel(float level);

    // Adjusts Wwise XAudio2 output speed (0.1 to 4.0) while playing back at non-1x speed.
    void SetOutputRate(float rate);

    // Game thread: unloads unwanted banks on the thread the game loads its own banks on, and
    // restores audio state if presenting stops.
    void OnGameTick();

    float Volume();
    void SetVolume(float volume);

#ifdef _WIN32
    // A stretch of a match's sounds as samples, for a saved clip: mixed by Wolper's own sound engine, as fast as it can,
    // and heard by no one meanwhile. Made, used and destroyed on one thread, which reads the game's files as it goes.
    // Another one waits until this one is destroyed.
    class Rendering {
    public:
        static constexpr int SampleRate = 48000;

        // What a play's clip starts with: none of the match's sounds for these seconds, and from `voiceAt` on the player's
        // Top Play intro voice line, which may run on into the play.
        struct Opening {
            double seconds = 0;
            double voiceAt = 0;
            int profile = 0;
            int skin = 0;
            int voicePref = 0;
        };

        // The streams must outlive it. The match's sounds start at `from`, after the opening.
        Rendering(const Streams& streams, std::uint8_t recorder, double from, const Opening& opening);
        ~Rendering();

        // The next samples, left and right in turn, as heard from there.
        void Next(const Listener& listener, const Hearing& hearing, std::span<std::int16_t> samples);

    private:
        struct State;
        void MixVoice(const Streams& streams, const Opening& opening);

        std::unique_ptr<State> state_;
        std::int64_t leadIn_ = 0;  // Samples still to mix before the first to keep.
        std::int64_t opening_ = 0; // Samples of it.
        std::int64_t given_ = 0;
        std::vector<float> voice_; // From the clip's first sample on, left and right in turn.
    };
#endif

} // namespace MatchLedger::SoundPlayer
