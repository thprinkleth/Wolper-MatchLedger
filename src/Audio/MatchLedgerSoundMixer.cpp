#include "Audio/MatchLedgerSoundMixer.h"

#ifndef _WIN32
#include <emscripten/emscripten.h>
#include <emscripten/webaudio.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <numbers>
#include <numeric>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef _WIN32
// MatchLedgerSoundMixer.js.
extern "C" {
void ml_mixer_keep_file(std::uint32_t medium, const std::uint8_t* bytes, std::size_t size);
void ml_mixer_decode(std::uint32_t medium);
void ml_mixer_resume_on_input(EMSCRIPTEN_WEBAUDIO_T context);
void ml_mixer_pcm_filled(std::uint32_t medium, int ok);
}
#endif

namespace MatchLedger::SoundMixer {

    namespace {

        // Both powers of two; the ring of ended voices holds one entry per voice.
        constexpr int MostVoices = 256;
        constexpr std::uint32_t QueueSize = 8192;
        constexpr std::size_t MostWaiting = 65536;
        // A voice's settings follow a change over this time, as WebAudio's setTargetAtTime did.
        constexpr float Follow = 0.02f;
        // A voice cut or started mid-waveform clicks; Wwise fades it over a few milliseconds instead.
        constexpr float Declick = 0.008f;
        // A voice that starts later than this, as one whose sound was still being decoded, starts as far into its
        // sound as it would be by now; one that starts sooner plays from its beginning, keeping its attack.
        constexpr float LateStart = 0.02f;
        // Wwise's filter amounts of 0 are no filter at all, rather than one at 20 kHz or 17 Hz.
        constexpr float NoLowCut = 20000.0f;
        constexpr float NoHighCut = 17.0f;
        constexpr std::size_t DecodedBudget = std::size_t{192} << 20;

        // --- Shared by the main thread and the audio thread ---

        enum class Kind : std::uint8_t {
            Start,
            Update,
            Stop,
            EndLoop,
            Listener,
        };

        struct Command {
            Kind kind = Kind::Update;
            std::uint16_t slot = 0;
            const float* pcm = nullptr; // Planar.
            std::uint32_t frames = 0;
            std::uint8_t channels = 1;
            bool spatial = false;
            std::int32_t loops = 1;
            float step = 1.0f; // The sound's frames per output frame.
            float fadeIn = 0.0f;
            std::int64_t at = 0; // The output frame it starts on.
            Mix mix;
            float fade = 0.0f;
            std::array<float, 9> listener{}; // Where, its front and its top.
        };

        std::array<Command, QueueSize> queue;
        std::atomic<std::uint32_t> queueWritten{0};
        std::atomic<std::uint32_t> queueRead{0};
        // A slot is used again only once its end has been taken, so it is never in the ring twice.
        std::array<std::uint16_t, MostVoices> ended{};
        std::atomic<std::uint32_t> endedWritten{0};
        std::atomic<std::uint32_t> endedRead{0};
        std::atomic<std::int64_t> framesDone{0};
        std::atomic<float> speed{1.0f};
        std::atomic<int> outputRate{SampleRate};

        // --- The audio thread, which on Windows is the caller's own ---

        using Vec3 = std::array<float, 3>;

        struct Filter {
            float low = 0.0f;
            float high = 0.0f;
            float highInBefore = 0.0f;
        };

        struct Voice {
            bool playing = false;
            const float* pcm = nullptr;
            std::uint32_t frames = 0;
            int channels = 1;
            bool spatial = false;
            int loopsLeft = 1; // 0 for ever.
            float step = 1.0f;
            double position = 0.0; // In the sound's frames.
            std::int64_t at = 0;
            Mix heard;
            Mix wanted;
            // Output left from the voice's left and right channel, then output right from them.
            std::array<float, 4> pan{};
            bool panSet = false;
            float fadeInLeft = 0.0f; // Output frames.
            float fadeInLength = 0.0f;
            float stopLeft = -1.0f; // Output frames until a stop ends the voice, or -1.
            float stopFall = 1.0f;
            float stopGain = 1.0f;
            std::array<Filter, 2> filters{};
        };

        struct Hearing {
            Vec3 at{};
            Vec3 front{0.0f, 0.0f, -1.0f};
            Vec3 top{0.0f, 1.0f, 0.0f};
        };

        std::array<Voice, MostVoices> slots;
        Hearing listener;

        float Dot(const Vec3& a, const Vec3& b) {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        Vec3 Cross(const Vec3& a, const Vec3& b) {
            return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        }

        bool Normalize(Vec3& v) {
            const float length = std::sqrt(Dot(v, v));
            if (!(length > 1e-9f)) return false;
            for (float& part : v)
                part /= length;
            return true;
        }

        // The voice's direction as WebAudio's PannerNode measures it, in degrees: 0 ahead, 90 to the right.
        double Azimuth(const Vec3& source) {
            Vec3 toSource{source[0] - listener.at[0], source[1] - listener.at[1], source[2] - listener.at[2]};
            Vec3 front = listener.front;
            Vec3 right = Cross(front, listener.top);
            if (!Normalize(toSource) || !Normalize(front) || !Normalize(right)) return 0.0;
            const Vec3 up = Cross(right, front);
            const float upward = Dot(toSource, up);
            Vec3 level{toSource[0] - up[0] * upward, toSource[1] - up[1] * upward, toSource[2] - up[2] * upward};
            if (!Normalize(level)) return 0.0;
            double azimuth = std::acos(std::clamp(Dot(level, right), -1.0f, 1.0f)) * 180.0 / std::numbers::pi;
            if (Dot(level, front) < 0.0f) azimuth = 360.0 - azimuth;
            return azimuth <= 270.0 ? 90.0 - azimuth : 450.0 - azimuth;
        }

        // WebAudio's equal-power panning, which the viewer used before: behind folds onto ahead, and a stereo
        // sound keeps the channel on the side it moves to.
        std::array<float, 4> PanOf(const Voice& voice) {
            if (!voice.spatial) return voice.channels == 1 ? std::array{1.0f, 0.0f, 1.0f, 0.0f} : std::array{1.0f, 0.0f, 0.0f, 1.0f};
            double azimuth = std::clamp(Azimuth({voice.wanted.x, voice.wanted.y, voice.wanted.z}), -180.0, 180.0);
            if (azimuth < -90.0)
                azimuth = -180.0 - azimuth;
            else if (azimuth > 90.0)
                azimuth = 180.0 - azimuth;
            const auto gains = [](double across) { return std::pair{static_cast<float>(std::cos(across * std::numbers::pi / 2.0)), static_cast<float>(std::sin(across * std::numbers::pi / 2.0))}; };
            if (voice.channels == 1) {
                const auto [left, right] = gains((azimuth + 90.0) / 180.0);
                return {left, 0.0f, right, 0.0f};
            }
            if (azimuth <= 0.0) {
                const auto [left, right] = gains((azimuth + 90.0) / 90.0);
                return {1.0f, left, 0.0f, right};
            }
            const auto [left, right] = gains(azimuth / 90.0);
            return {left, 0.0f, right, 1.0f};
        }

        float FilterFactor(float cutoff, int rate) {
            return std::exp(-2.0f * std::numbers::pi_v<float> * std::min(cutoff, rate * 0.49f) / static_cast<float>(rate));
        }

        // Catmull-Rom between b and c.
        float Hermite(float a, float b, float c, float d, float t) {
            const float c1 = 0.5f * (c - a);
            const float c2 = a - 2.5f * b + 2.0f * c - 0.5f * d;
            const float c3 = 0.5f * (d - a) + 1.5f * (b - c);
            return ((c3 * t + c2) * t + c1) * t + b;
        }

        float SampleAt(const Voice& voice, int channel, std::int64_t index) {
            const auto frames = static_cast<std::int64_t>(voice.frames);
            if (index < 0 || index >= frames) {
                if (voice.loopsLeft == 1) return 0.0f;
                index = ((index % frames) + frames) % frames;
            }
            return voice.pcm[channel * frames + index];
        }

        void End(std::size_t slot) {
            slots[slot].playing = false;
            const std::uint32_t at = endedWritten.load(std::memory_order_relaxed);
            ended[at & (MostVoices - 1)] = static_cast<std::uint16_t>(slot);
            endedWritten.store(at + 1, std::memory_order_release);
        }

        void Apply(const Command& command, std::int64_t now) {
            const int rate = outputRate.load(std::memory_order_relaxed);
            Voice& voice = slots[command.slot];
            switch (command.kind) {
                case Kind::Start: {
                    voice = {};
                    voice.playing = true;
                    if (!command.pcm || !command.frames) {
                        End(command.slot);
                        return;
                    }
                    voice.pcm = command.pcm;
                    voice.frames = command.frames;
                    voice.channels = command.channels;
                    voice.spatial = command.spatial;
                    voice.loopsLeft = command.loops;
                    voice.step = command.step;
                    voice.at = command.at;
                    voice.heard = command.mix;
                    voice.wanted = command.mix;
                    float fadeIn = command.fadeIn;
                    const std::int64_t late = now - command.at;
                    if (late > static_cast<std::int64_t>(LateStart * rate)) {
                        voice.position = static_cast<double>(late) * voice.step * voice.heard.rate * speed.load(std::memory_order_relaxed);
                        const double passes = std::floor(voice.position / voice.frames);
                        if (voice.loopsLeft != 0 && passes >= voice.loopsLeft) {
                            End(command.slot);
                            return;
                        }
                        voice.position -= passes * voice.frames;
                        if (voice.loopsLeft > 1) voice.loopsLeft -= static_cast<int>(passes);
                        fadeIn = std::max(fadeIn, Declick);
                    }
                    voice.at = std::max(voice.at, now);
                    voice.fadeInLength = fadeIn * rate;
                    voice.fadeInLeft = voice.fadeInLength;
                    return;
                }
                case Kind::Update:
                    voice.wanted = command.mix;
                    return;
                case Kind::Stop: {
                    if (!voice.playing) return;
                    if (voice.at > now) {
                        End(command.slot);
                        return;
                    }
                    // Falls as setTargetAtTime does over a quarter of the fade, and ends when the fade does.
                    const float length = std::max(command.fade, Declick) * rate;
                    if (voice.stopLeft < 0.0f || length < voice.stopLeft) {
                        voice.stopLeft = length;
                        voice.stopFall = std::exp(-4.0f / length);
                    }
                    return;
                }
                case Kind::EndLoop:
                    voice.loopsLeft = 1;
                    return;
                case Kind::Listener:
                    listener = {{command.listener[0], command.listener[1], command.listener[2]}, {command.listener[3], command.listener[4], command.listener[5]}, {command.listener[6], command.listener[7], command.listener[8]}};
                    return;
            }
        }

        // One quantum of a voice, added to the output; false once the voice has ended.
        bool Render(Voice& voice, float* left, float* right, int count, std::int64_t now, float follow, float playSpeed) {
            int first = 0;
            if (voice.at > now) {
                if (voice.at >= now + count) return true;
                first = static_cast<int>(voice.at - now);
            }
            const int rate = outputRate.load(std::memory_order_relaxed);

            // Settings move toward what was asked once a quantum, and gain and panning slide across it.
            const float gainFrom = voice.heard.gain;
            voice.heard.gain += (voice.wanted.gain - voice.heard.gain) * follow;
            voice.heard.rate += (voice.wanted.rate - voice.heard.rate) * follow;
            voice.heard.lowCut += (voice.wanted.lowCut - voice.heard.lowCut) * follow;
            voice.heard.highCut += (voice.wanted.highCut - voice.heard.highCut) * follow;
            const std::array<float, 4> panTo = PanOf(voice);
            if (!voice.panSet) {
                voice.pan = panTo;
                voice.panSet = true;
            }
            const std::array<float, 4> panFrom = voice.pan;
            for (std::size_t i = 0; i < panTo.size(); ++i)
                voice.pan[i] += (panTo[i] - voice.pan[i]) * follow;

            const bool lowPass = voice.heard.lowCut < NoLowCut;
            const bool highPass = voice.heard.highCut > NoHighCut + 0.5f;
            const float low = FilterFactor(voice.heard.lowCut, rate);
            const float high = FilterFactor(voice.heard.highCut, rate);
            const double step = voice.step * voice.heard.rate * playSpeed;
            const auto frames = static_cast<double>(voice.frames);

            for (int i = first; i < count; ++i) {
                if (voice.position >= frames) {
                    if (voice.loopsLeft == 1) return false;
                    voice.position = std::fmod(voice.position, frames);
                    if (voice.loopsLeft > 1) --voice.loopsLeft;
                }
                const auto index = static_cast<std::int64_t>(voice.position);
                const auto t = static_cast<float>(voice.position - static_cast<double>(index));
                std::array<float, 2> in{};
                for (int channel = 0; channel < voice.channels; ++channel) {
                    const float x = Hermite(SampleAt(voice, channel, index - 1), SampleAt(voice, channel, index), SampleAt(voice, channel, index + 1), SampleAt(voice, channel, index + 2), t);
                    // One-pole low-pass, then one-pole high-pass, as Wwise filters a voice.
                    Filter& filter = voice.filters[channel];
                    filter.low = (1.0f - low) * x + low * filter.low;
                    const float highIn = lowPass ? filter.low : x;
                    filter.high = high * (filter.high + highIn - filter.highInBefore);
                    filter.highInBefore = highIn;
                    in[channel] = highPass ? filter.high : highIn;
                }

                float envelope = 1.0f;
                if (voice.fadeInLeft > 0.0f) {
                    envelope = 1.0f - voice.fadeInLeft / voice.fadeInLength;
                    voice.fadeInLeft -= 1.0f;
                }
                if (voice.stopLeft >= 0.0f) {
                    voice.stopGain *= voice.stopFall;
                    envelope *= voice.stopGain;
                    voice.stopLeft -= 1.0f;
                    if (voice.stopLeft <= 0.0f) return false;
                }
                const float across = static_cast<float>(i + 1) / static_cast<float>(count);
                const float gain = (gainFrom + (voice.heard.gain - gainFrom) * across) * envelope;
                std::array<float, 4> pan;
                for (std::size_t k = 0; k < pan.size(); ++k)
                    pan[k] = panFrom[k] + (voice.pan[k] - panFrom[k]) * across;
                left[i] += gain * (pan[0] * in[0] + pan[1] * in[1]);
                right[i] += gain * (pan[2] * in[0] + pan[3] * in[1]);
                voice.position += step;
            }
            return true;
        }

        void MixInto(float* left, float* right, int count) {
            const std::int64_t now = framesDone.load(std::memory_order_relaxed);
            const std::uint32_t written = queueWritten.load(std::memory_order_acquire);
            std::uint32_t read = queueRead.load(std::memory_order_relaxed);
            for (; read != written; ++read)
                Apply(queue[read & (QueueSize - 1)], now);
            queueRead.store(read, std::memory_order_release);

            const float follow = 1.0f - std::exp(-static_cast<float>(count) / (Follow * outputRate.load(std::memory_order_relaxed)));
            const float playSpeed = speed.load(std::memory_order_relaxed);
            for (std::size_t slot = 0; slot < slots.size(); ++slot) {
                if (slots[slot].playing && !Render(slots[slot], left, right, count, now, follow, playSpeed)) End(slot);
            }
            framesDone.store(now + count, std::memory_order_release);
        }

#ifndef _WIN32
        bool Process(int, const AudioSampleFrame*, int outputCount, AudioSampleFrame* outputs, int, const AudioParamFrame*, void*) {
            // The page plays the game's mix at the game's own 100%, which is far louder than a page should be.
            constexpr float OutputGain = 0.2f;
            if (outputCount < 1 || outputs[0].numberOfChannels < 2) return true;
            const int count = outputs[0].samplesPerChannel;
            float* left = outputs[0].data;
            std::fill_n(left, count * outputs[0].numberOfChannels, 0.0f);
            MixInto(left, left + count, count);
            for (int i = 0; i < 2 * count; ++i)
                left[i] *= OutputGain;
            return true;
        }
#endif

        // --- The main thread ---

        struct Sound {
            float* pcm = nullptr;
            std::uint32_t frames = 0;
            int channels = 0;
            int rate = 0;
            bool decoded = false;
            bool asked = false;
            bool failed = false;
            int users = 0; // Voices playing it or waiting for it.
            std::uint64_t used = 0;
            std::vector<int> waiting;
        };

        struct Started {
            int slot = 0;
            bool sent = false; // Its start is queued for the audio thread.
            std::int64_t at = 0;
            Play play;
        };

        // The first is taken from the end.
        std::vector<int> EverySlot() {
            std::vector<int> every(MostVoices);
            std::iota(every.rbegin(), every.rend(), 0);
            return every;
        }

        std::unordered_map<std::uint32_t, Sound> sounds;
        std::unordered_map<int, Started> voices;
        std::array<int, MostVoices> slotVoice{};
        std::vector<int> freeSlots = EverySlot();
        std::vector<int> endedHere;
        std::deque<Command> overflow;
        std::size_t decodedBytes = 0;
        std::uint64_t useCount = 0;

        bool Push(const Command& command) {
            const std::uint32_t written = queueWritten.load(std::memory_order_relaxed);
            if (written - queueRead.load(std::memory_order_acquire) >= QueueSize) return false;
            queue[written & (QueueSize - 1)] = command;
            queueWritten.store(written + 1, std::memory_order_release);
            return true;
        }

        void Flush() {
            while (!overflow.empty() && Push(overflow.front()))
                overflow.pop_front();
        }

        void Send(const Command& command) {
            if (overflow.empty() && Push(command)) return;
            if (overflow.size() < MostWaiting) overflow.push_back(command);
        }

        void Release(const Started& voice) {
            slotVoice[voice.slot] = 0;
            freeSlots.push_back(voice.slot);
            if (const auto found = sounds.find(voice.play.medium); found != sounds.end()) --found->second.users;
        }

        void EndHere(int id) {
            const auto found = voices.find(id);
            if (found == voices.end()) return;
            Release(found->second);
            voices.erase(found);
            endedHere.push_back(id);
        }

        void SendStart(Started& voice, const Sound& sound) {
            Command command;
            command.kind = Kind::Start;
            command.slot = static_cast<std::uint16_t>(voice.slot);
            command.pcm = sound.pcm;
            command.frames = sound.frames;
            command.channels = static_cast<std::uint8_t>(sound.channels);
            command.spatial = voice.play.spatial;
            command.loops = voice.play.loops;
            command.step = static_cast<float>(sound.rate) / static_cast<float>(outputRate.load(std::memory_order_relaxed));
            command.fadeIn = voice.play.fadeIn;
            command.at = voice.at;
            command.mix = voice.play.mix;
            voice.sent = true;
            Send(command);
        }

        // Decoded sounds past the budget that nothing plays are dropped, the longest unheard first, and decoded again
        // when they play: the page keeps their files.
        void Trim() {
            if (decodedBytes <= DecodedBudget) return;
            std::vector<std::pair<std::uint64_t, std::uint32_t>> idle;
            for (const auto& [id, sound] : sounds) {
                if (sound.decoded && !sound.users) idle.emplace_back(sound.used, id);
            }
            std::sort(idle.begin(), idle.end());
            for (const auto& [used, id] : idle) {
                if (decodedBytes <= DecodedBudget / 4 * 3) break;
                Sound& sound = sounds[id];
                decodedBytes -= std::size_t{sound.frames} * sound.channels * sizeof(float);
                std::free(sound.pcm);
                sound = {};
            }
        }

#ifdef _WIN32
        // Nothing has to be up before a voice can play.
        bool Begin() {
            return true;
        }
#else
        EMSCRIPTEN_WEBAUDIO_T context = 0;
        bool ready = false;

        void WhenNodeMade(EMSCRIPTEN_WEBAUDIO_T, bool success, void*) {
            if (!success) {
                std::puts("The replay's sound could not start: the browser refused its mixer.");
                return;
            }
            int channels[] = {2};
            EmscriptenAudioWorkletNodeCreateOptions options{.numberOfInputs = 0, .numberOfOutputs = 1, .outputChannelCounts = channels};
            const EMSCRIPTEN_WEBAUDIO_T node = emscripten_create_wasm_audio_worklet_node(context, "ml-mixer", &options, Process, nullptr);
            emscripten_audio_node_connect(node, context, 0, 0);
            ready = true;
        }

        void WhenWorkletStarted(EMSCRIPTEN_WEBAUDIO_T, bool success, void*) {
            if (!success) {
                std::puts("The replay's sound could not start: the browser has no audio worklets here.");
                return;
            }
            static const WebAudioWorkletProcessorCreateOptions processor{.name = "ml-mixer"};
            emscripten_create_wasm_audio_worklet_processor_async(context, &processor, WhenNodeMade, nullptr);
        }

        // Starts the output at the first call; true once a voice can play.
        bool Begin() {
            if (context) return ready && emscripten_audio_context_state(context) == AUDIO_CONTEXT_STATE_RUNNING;
            const EmscriptenWebAudioCreateAttributes attributes{.latencyHint = "balanced", .sampleRate = SampleRate};
            context = emscripten_create_audio_context(&attributes);
            outputRate.store(emscripten_audio_context_sample_rate(context), std::memory_order_relaxed);
            ml_mixer_resume_on_input(context);
            constexpr std::uint32_t StackSize = 64 * 1024;
            void* stack = std::aligned_alloc(16, StackSize);
            emscripten_start_wasm_audio_worklet_thread_async(context, stack, StackSize, WhenWorkletStarted, nullptr);
            return false;
        }
#endif

    } // namespace

#ifdef _WIN32
    double Now() {
        return static_cast<double>(framesDone.load(std::memory_order_relaxed)) / SampleRate;
    }

    bool Has(std::uint32_t medium) {
        const auto found = sounds.find(medium);
        return found != sounds.end() && (found->second.decoded || found->second.failed);
    }

    void PutSamples(std::uint32_t medium, std::span<const std::uint8_t> samples, int channels, int rate) {
        // Before this one is in, which nothing plays yet.
        Trim();
        Sound& sound = sounds[medium];
        sound.used = ++useCount;
        sound.pcm = samples.empty() ? nullptr : static_cast<float*>(std::malloc(samples.size()));
        if (!sound.pcm) {
            sound.failed = true;
            return;
        }
        std::memcpy(sound.pcm, samples.data(), samples.size());
        sound.frames = static_cast<std::uint32_t>(samples.size() / (channels * sizeof(float)));
        sound.channels = channels;
        sound.rate = rate;
        sound.decoded = true;
        decodedBytes += samples.size();
    }

    void Render(float* left, float* right, int count) {
        std::fill_n(left, count, 0.0f);
        std::fill_n(right, count, 0.0f);
        MixInto(left, right, count);
    }

    void Reset() {
        for (const auto& [medium, sound] : sounds)
            std::free(sound.pcm);
        sounds.clear();
        voices.clear();
        slotVoice = {};
        freeSlots = EverySlot();
        endedHere.clear();
        overflow.clear();
        decodedBytes = 0;
        slots = {};
        listener = {};
        queueRead.store(queueWritten.load());
        endedRead.store(endedWritten.load());
        framesDone.store(0);
    }
#else
    double Now() {
        return emscripten_get_now() / 1000.0;
    }

    void PutMedium(std::uint32_t medium, std::span<const std::uint8_t> bytes) {
        if (!bytes.empty()) {
            ml_mixer_keep_file(medium, bytes.data(), bytes.size());
            return;
        }
        Sound& sound = sounds[medium];
        sound.failed = true;
        for (const int id : std::exchange(sound.waiting, {}))
            EndHere(id);
    }
#endif

    void Start(int id, const Play& play) {
        const bool canPlay = Begin();
        Sound& sound = sounds[play.medium];
        if (!canPlay || freeSlots.empty() || sound.failed) {
            endedHere.push_back(id);
            return;
        }
        const int slot = freeSlots.back();
        freeSlots.pop_back();
        slotVoice[slot] = id;
        ++sound.users;
        sound.used = ++useCount;
        const auto at = framesDone.load(std::memory_order_relaxed) + std::llround(play.delay * outputRate.load(std::memory_order_relaxed));
        Started& voice = voices[id] = {slot, false, at, play};
        if (sound.decoded) {
            SendStart(voice, sound);
            return;
        }
#ifndef _WIN32
        sound.waiting.push_back(id);
        if (!std::exchange(sound.asked, true)) ml_mixer_decode(play.medium);
#endif
    }

    void Update(int id, const Mix& mix) {
        const auto found = voices.find(id);
        if (found == voices.end()) return;
        if (!found->second.sent) {
            found->second.play.mix = mix;
            return;
        }
        Command command;
        command.kind = Kind::Update;
        command.slot = static_cast<std::uint16_t>(found->second.slot);
        command.mix = mix;
        Send(command);
    }

    void Stop(int id, float fade) {
        const auto found = voices.find(id);
        if (found == voices.end()) return;
        if (!found->second.sent) {
            std::erase(sounds[found->second.play.medium].waiting, id);
            EndHere(id);
            return;
        }
        Command command;
        command.kind = Kind::Stop;
        command.slot = static_cast<std::uint16_t>(found->second.slot);
        command.fade = fade;
        Send(command);
    }

    void EndLoop(int id) {
        const auto found = voices.find(id);
        if (found == voices.end()) return;
        if (!found->second.sent) {
            found->second.play.loops = 1;
            return;
        }
        Command command;
        command.kind = Kind::EndLoop;
        command.slot = static_cast<std::uint16_t>(found->second.slot);
        Send(command);
    }

    void TakeEnded(std::vector<int>& into) {
        into.clear();
        Flush();
        into.swap(endedHere);
        const std::uint32_t written = endedWritten.load(std::memory_order_acquire);
        std::uint32_t read = endedRead.load(std::memory_order_relaxed);
        for (; read != written; ++read) {
            const int id = slotVoice[ended[read & (MostVoices - 1)]];
            if (const auto found = voices.find(id); found != voices.end()) {
                Release(found->second);
                voices.erase(found);
            }
            into.push_back(id);
        }
        endedRead.store(read, std::memory_order_release);
    }

    void SetListener(const float (&at)[3], const float (&front)[3], const float (&top)[3]) {
        Begin();
        Command command;
        command.kind = Kind::Listener;
        command.listener = {at[0], at[1], at[2], front[0], front[1], front[2], top[0], top[1], top[2]};
        Send(command);
    }

    void SetRate(float rate) {
        speed.store(rate, std::memory_order_relaxed);
    }

} // namespace MatchLedger::SoundMixer

#ifndef _WIN32
// The page's decoder (MatchLedgerSoundMixer.js) asks for room for a decoded sound, planar, then says whether it filled
// it. No room means it has nothing to fill.
extern "C" EMSCRIPTEN_KEEPALIVE float* ml_mixer_pcm_room(std::uint32_t medium, std::uint32_t frames, int channels, int rate) {
    using namespace MatchLedger::SoundMixer;
    Sound& sound = sounds[medium];
    if (sound.decoded || sound.pcm) return nullptr;
    sound.pcm = static_cast<float*>(std::malloc(std::size_t{frames} * channels * sizeof(float)));
    sound.frames = frames;
    sound.channels = channels;
    sound.rate = rate;
    if (!sound.pcm) ml_mixer_pcm_filled(medium, 0);
    return sound.pcm;
}

extern "C" EMSCRIPTEN_KEEPALIVE void ml_mixer_pcm_filled(std::uint32_t medium, int ok) {
    using namespace MatchLedger::SoundMixer;
    Sound& sound = sounds[medium];
    if (sound.decoded) return;
    sound.asked = false;
    const std::vector<int> waiting = std::exchange(sound.waiting, {});
    if (!ok || !sound.pcm || !sound.frames) {
        std::free(sound.pcm);
        sound.pcm = nullptr;
        sound.failed = true;
        for (const int id : waiting)
            EndHere(id);
        return;
    }
    sound.decoded = true;
    decodedBytes += std::size_t{sound.frames} * sound.channels * sizeof(float);
    for (const int id : waiting) {
        if (const auto found = voices.find(id); found != voices.end()) SendStart(found->second, sound);
    }
    Trim();
}
#endif
