#pragma once

#include <cstdint>
#include <span>
#include <vector>

// The browser viewer's sound output: one mixer on the browser's audio thread plays every voice the Wwise engine
// (MatchLedgerWebWwise) starts, with its gain, pitch, filters and panning. The page decodes each sound once, at its own
// sample rate, into the viewer's memory (MatchLedgerWebMixer.js); nothing else of WebAudio is used, so a voice costs
// the browser no nodes and no automation. Every call is made on the page's main thread.
namespace MatchLedger::WebMixer {

    // Where a voice is, in WebAudio's right-handed space, and how it sounds.
    struct Mix {
        float gain = 1.0f;
        float rate = 1.0f; // Pitch, as a playback speed.
        float lowCut = 20000.0f;
        float highCut = 17.0f;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
    };

    struct Play {
        std::uint32_t medium = 0;
        double delay = 0.0;
        int loops = 1; // 0 loops until stopped.
        bool spatial = false;
        float fadeIn = 0.0f;
        Mix mix;
    };

    // A sound file (Ogg Vorbis or WAV) as the game-file reader made it; empty when it couldn't be read.
    void PutMedium(std::uint32_t medium, std::span<const std::uint8_t> bytes);

    // A voice whose sound isn't decoded yet starts once it is, as far into the sound as it would be by then.
    void Start(int voice, const Play& play);
    void Update(int voice, const Mix& mix);
    void Stop(int voice, float fade);
    void EndLoop(int voice);

    // The voices that ended since the last call.
    void TakeEnded(std::vector<int>& into);

    void SetListener(const float (&at)[3], const float (&front)[3], const float (&top)[3]);

    // How fast everything plays, as the replay's speed.
    void SetRate(float rate);

} // namespace MatchLedger::WebMixer
