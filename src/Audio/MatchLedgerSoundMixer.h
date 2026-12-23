#pragma once

#include <cstdint>
#include <span>
#include <vector>

// One mixer for every voice the sound engine (MatchLedgerSoundEngine) starts, with its gain, pitch, filters and panning.
// In the browser it runs on the browser's audio thread: the page decodes each sound once, at its own sample rate, into the
// viewer's memory (MatchLedgerSoundMixer.js); nothing else of WebAudio is used, so a voice costs the browser no nodes and
// no automation. On Windows it mixes a clip's sound into memory, as fast as it is asked to (Render).
// Every call is made on one thread, the page's main one in the browser.
namespace MatchLedger::SoundMixer {

    // The browser resamples the mix to the speakers' rate; the game's sounds are mostly 48 kHz, so most play sample for
    // sample.
    constexpr int SampleRate = 48000;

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

    // Seconds, for what is to happen later: the clock's in the browser, else those mixed so far.
    double Now();

#ifdef _WIN32
    // Whether the sound's samples are here. Those unheard for long are dropped.
    bool Has(std::uint32_t medium);
    // One or two channels of 32-bit floats, each after the one before; empty when the sound couldn't be read.
    void PutSamples(std::uint32_t medium, std::span<const std::uint8_t> samples, int channels, int rate);
    // The next samples of the mix, `count` a side.
    void Render(float* left, float* right, int count);
    // Back to nothing playing, with no sound held.
    void Reset();
#else
    // A sound file (Ogg Vorbis or WAV) as the game-file reader made it; empty when it couldn't be read.
    void PutMedium(std::uint32_t medium, std::span<const std::uint8_t> bytes);
#endif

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

} // namespace MatchLedger::SoundMixer
