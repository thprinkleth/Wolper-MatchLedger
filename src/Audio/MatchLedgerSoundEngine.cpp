#include "Audio/MatchLedgerSoundEngine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Audio/MatchLedgerSoundMixer.h"
#include "Audio/MatchLedgerWwiseBank.h"
#include "Product/MatchLedgerRuntime.h"
#include "src/Game/UpkTool.h"

namespace MatchLedger::SoundEngine {

    namespace {

        using namespace WwiseBank;
        namespace fs = std::filesystem;

        constexpr int MostNested = 16;
        constexpr std::uint8_t PlayAction = 0x04;
        constexpr std::uint8_t StopAction = 0x01;
        constexpr std::uint8_t SetStateAction = 0x12;
        constexpr std::uint8_t SetSwitchAction = 0x19;
        constexpr std::uint8_t BreakAction = 0x1C;
        constexpr std::uint8_t PlayEventAction = 0x21;

        // --- Banks: loaded on the player's runner thread, read anywhere through a snapshot ---

        struct Loaded {
            std::wstring name;
            std::string path;
            Package package;
        };

        struct MediumAt {
            const Loaded* package = nullptr;
            Medium medium;
        };

        struct Catalogue {
            std::vector<std::shared_ptr<const Loaded>> packages;
            std::unordered_map<std::uint32_t, const Node*> nodes;
            std::unordered_map<std::uint32_t, const Action*> actions;
            std::unordered_map<std::uint32_t, const std::vector<std::uint32_t>*> events;
            std::unordered_map<std::uint32_t, const Attenuation*> attenuations;
            std::unordered_map<std::uint32_t, MediumAt> media;
            std::unordered_map<std::uint32_t, const Bus*> buses;
            const std::unordered_map<std::uint32_t, Parameter>* parameters = nullptr;
            float volumeThreshold = Curve::Silent;

            template<class T>
            static const T* Find(const std::unordered_map<std::uint32_t, const T*>& map, std::uint32_t id) {
                const auto found = map.find(id);
                return found == map.end() ? nullptr : found->second;
            }
        };

        std::mutex banksLock;
        std::vector<std::shared_ptr<const Loaded>> loaded;
        std::mutex catalogueLock;
        std::shared_ptr<const Catalogue> catalogue = std::make_shared<const Catalogue>();

        std::shared_ptr<const Catalogue> Current() {
            std::scoped_lock hold(catalogueLock);
            return catalogue;
        }

        // Under banksLock.
        void Rebuild() {
            auto made = std::make_shared<Catalogue>();
            made->packages = loaded;
            for (const auto& package : loaded) {
                for (const auto& bank : package->package.banks) {
                    for (const auto& [id, node] : bank.nodes)
                        made->nodes.try_emplace(id, &node);
                    for (const auto& [id, action] : bank.actions)
                        made->actions.try_emplace(id, &action);
                    for (const auto& [id, actions] : bank.events)
                        made->events.try_emplace(id, &actions);
                    for (const auto& [id, attenuation] : bank.attenuations)
                        made->attenuations.try_emplace(id, &attenuation);
                    for (const auto& [id, medium] : bank.media)
                        made->media.try_emplace(id, MediumAt{package.get(), medium});
                    for (const auto& [id, bus] : bank.buses)
                        made->buses.try_emplace(id, &bus);
                    if (!made->parameters && !bank.parameters.empty()) {
                        made->parameters = &bank.parameters;
                        made->volumeThreshold = bank.volumeThreshold;
                    }
                }
            }
            for (const auto& package : loaded) {
                for (const auto& [id, medium] : package->package.streamed)
                    made->media.try_emplace(id, MediumAt{package.get(), medium});
            }
            std::scoped_lock hold(catalogueLock);
            catalogue = std::move(made);
        }

        bool SameName(const std::wstring& a, const std::wstring& b) {
            return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](wchar_t x, wchar_t y) { return std::towlower(x) == std::towlower(y); });
        }

        // A bank is loaded by its package's name, from the cooked folder or a language folder in it, as the
        // game's file packager finds it.
        std::vector<fs::path> PackagesNamed(const std::wstring& name) {
            const fs::path cooked = Runtime::CookedFolder();
            const fs::path file = name + L".pck";
            std::vector<fs::path> found;
            std::error_code error;
            if (fs::exists(cooked / file, error)) found.push_back(cooked / file);
            for (fs::directory_iterator it(cooked, error), end; !error && it != end; it.increment(error)) {
                std::error_code inner;
                if (it->is_directory(inner) && fs::exists(it->path() / file, inner)) found.push_back(it->path() / file);
            }
            return found;
        }

        // Under banksLock. Reads every package of that name; true when one held a bank.
        bool ReadPackagesNamed(const std::wstring& name, std::uint32_t* bank) {
            bool any = false;
            for (const auto& path : PackagesNamed(name)) {
                auto package = ReadPackage(path);
                if (!package) continue;
                if (!any && bank && !package->banks.empty()) *bank = package->banks.front().id;
                any = any || !package->banks.empty();
                loaded.push_back(std::make_shared<const Loaded>(Loaded{name, GameFiles::Utf8(path), std::move(*package)}));
            }
            return any;
        }

        int LoadBank(const wchar_t* name, int, std::uint32_t& bank) {
            if (!name) return 0;
            std::scoped_lock hold(banksLock);
            // The game loads its Init bank itself: the buses and the game parameters' start values.
            static constexpr wchar_t Init[] = L"Init";
            const bool initRead = std::none_of(loaded.begin(), loaded.end(), [](const auto& package) { return SameName(package->name, Init); }) && ReadPackagesNamed(Init, nullptr);
            for (const auto& package : loaded) {
                if (!SameName(package->name, name) || package->package.banks.empty()) continue;
                bank = package->package.banks.front().id;
                if (initRead) Rebuild();
                return WwiseApi::AkSuccess;
            }

            const bool any = ReadPackagesNamed(name, &bank);
            if (any || initRead) Rebuild();
            return any ? WwiseApi::AkSuccess : 0;
        }

        int UnloadBank(const wchar_t* name, const void*, WwiseApi::Wwise::BankCallback done, void* cookie) {
            if (!name) return 0;
            {
                std::scoped_lock hold(banksLock);
                std::erase_if(loaded, [name](const std::shared_ptr<const Loaded>& package) { return SameName(package->name, name); });
                Rebuild();
            }
            if (done) done(0, nullptr, WwiseApi::AkSuccess, -1, cookie);
            return WwiseApi::AkSuccess;
        }

#ifdef _WIN32
        // --- Sounds read as they are first played: nothing plays on until they are in ---

        void Fetch(const Catalogue& from, std::uint32_t medium) {
            if (SoundMixer::Has(medium)) return;
            UpkTool::Reply reply;
            if (const auto at = from.media.find(medium); at != from.media.end()) reply = UpkTool::ReadSound(at->second.package->path, at->second.medium.offset, at->second.medium.size);
            if (reply.error.empty() && !reply.payloads.empty())
                SoundMixer::PutSamples(medium, reply.payloads.front(), reply.result.value("channels", 1), reply.result.value("sampleRate", SoundMixer::SampleRate));
            else
                SoundMixer::PutSamples(medium, {}, 1, SoundMixer::SampleRate);
        }
#else
        // --- Sounds fetched through the game-file reader, handed to the page on the main thread ---

        struct Arrival {
            std::uint32_t medium = 0;
            std::vector<std::uint8_t> bytes;
        };

        std::mutex fetchLock;
        std::unordered_set<std::uint32_t> asked;
        std::vector<Arrival> arrivals;
        std::deque<std::uint32_t> ahead; // Sounds to fetch before they play, earliest first.
        int chainsAhead = 0;

        // `then` runs once the sound is in, or at once when it was asked for before.
        void Fetch(const Catalogue& from, std::uint32_t medium, GameFiles::Priority priority = GameFiles::Priority::Urgent, std::function<void()> then = {}) {
            const auto at = from.media.find(medium);
            bool first = false;
            {
                std::scoped_lock hold(fetchLock);
                first = at != from.media.end() && asked.insert(medium).second;
            }
            if (!first) {
                if (then) then();
                return;
            }
            GameFiles::Run(
                [medium, path = at->second.package->path, where = at->second.medium, then = std::move(then)](const GameFiles::Call& call) {
                    auto reply = call("wolper.wem", {{"path", path}, {"offset", where.offset}, {"size", where.size}});
                    Arrival arrival{medium, {}};
                    if (reply.error.empty() && !reply.payloads.empty()) arrival.bytes = std::move(reply.payloads.front());
                    {
                        std::scoped_lock hold(fetchLock);
                        arrivals.push_back(std::move(arrival));
                    }
                    if (then) then();
                },
                priority);
        }

        // In a few chains of one sound at a time, so that what the picture waits for, a map's or a champion's reading,
        // never queues behind a match's worth of sounds, while every reader can take them.
        constexpr int AheadChains = 4;

        void FetchAhead() {
            std::uint32_t medium = 0;
            {
                std::scoped_lock hold(fetchLock);
                while (!ahead.empty() && asked.contains(ahead.front()))
                    ahead.pop_front();
                if (ahead.empty()) {
                    --chainsAhead;
                    return;
                }
                medium = ahead.front();
                ahead.pop_front();
            }
            Fetch(*Current(), medium, GameFiles::Priority::Idle, [] { GameFiles::RunAside(FetchAhead); });
        }

        // The sounds a node can play, through every container below it, in the order first met.
        void MediaOf(const Catalogue& from, std::uint32_t id, std::vector<std::uint32_t>& media, std::unordered_set<std::uint32_t>& seen, int depth) {
            const Node* node = Catalogue::Find(from.nodes, id);
            if (!node || depth > MostNested) return;
            if (node->kind == Kind::Sound) {
                if (seen.insert(node->medium).second) media.push_back(node->medium);
                return;
            }
            for (const auto child : node->children)
                MediaOf(from, child, media, seen, depth + 1);
        }

        // The events come in the order the recording posts them, so the sounds heard first are fetched first.
        void Prefetch(const std::uint32_t* events, std::size_t count) {
            const auto from = Current();
            std::vector<std::uint32_t> media;
            std::unordered_set<std::uint32_t> seen;
            for (std::size_t i = 0; i < count; ++i) {
                const auto* actions = Catalogue::Find(from->events, events[i]);
                if (!actions) continue;
                for (const auto id : *actions) {
                    const Action* action = Catalogue::Find(from->actions, id);
                    if (action && (action->type >> 8) == PlayAction) MediaOf(*from, action->target, media, seen, 0);
                }
            }
            int starting = 0;
            {
                std::scoped_lock hold(fetchLock);
                ahead.assign(media.begin(), media.end());
                starting = AheadChains - std::exchange(chainsAhead, AheadChains);
            }
            for (; starting > 0; --starting)
                FetchAhead();
        }
#endif

        // --- Game objects, voices and actions: one thread only, the page's main one in the browser ---

        struct Vec {
            float x = 0.0f;
            float y = 0.0f;
            float z = 0.0f;
        };

        struct Object {
            Vec at;
            std::uint32_t listeners = 1;
            float volume = 1.0f;
            std::unordered_map<std::uint32_t, std::uint32_t> switches;
            std::unordered_map<std::uint32_t, float> parameters;
        };

        struct Listener {
            Vec at;
            Vec front{0.0f, 0.0f, 1.0f};
            Vec top{0.0f, 1.0f, 0.0f};
        };

        // What blend containers above a sound add to it: a layer's crossfade, and its curves.
        struct Blended {
            std::uint32_t parameter = 0;
            const Curve* crossfade = nullptr;
            const std::vector<Rtpc>* rtpcs = nullptr;
        };

        using Blend = std::vector<Blended>;

        // A voice's volume, pitch and filters, added up over its sound, containers, layers and buses.
        struct Mix {
            float db = 0.0f;
            float cents = 0.0f;
            float lowPass = 0.0f;
            float highPass = 0.0f;
        };

        // A curve that follows the voice's distance to the listener.
        struct Moving {
            const Curve* curve = nullptr;
            Param param = Param::Volume;
            bool crossfade = false;
        };

        struct Voice {
            std::uint64_t object = 0;
            std::uint32_t playing = 0;
            int sequence = 0;
            std::vector<std::uint32_t> chain; // The sound and its parents.
            std::vector<std::uint32_t> buses; // Its bus and the buses above it.
            std::vector<Moving> moving;
            const Attenuation* attenuation = nullptr;
            bool threeD = false;
            bool stopped = false;
            Mix mix;
            double sentGain = -1.0;
            double sentRate = -1.0;
            double sentLowCut = -1.0;
            double sentHighCut = -1.0;
            Vec sentAt;
        };

        // A continuous random or sequence container, playing its items one after the other.
        struct Sequence {
            std::uint32_t container = 0;
            std::uint64_t object = 0;
            std::uint32_t playing = 0;
            std::vector<std::uint32_t> items;
            std::size_t next = 0;
            int loopsLeft = 1; // 0 for ever.
            int voices = 0;
            bool started = false;
        };

        struct Pending {
            double at = 0.0;
            std::uint64_t object = 0;
            std::uint32_t playing = 0;
            const Action* action = nullptr;
            int sequence = 0;
        };

        // A container's place in its playlist, per game object unless the container is global.
        struct Picks {
            std::size_t next = 0;
            std::vector<std::uint32_t> recent;
            std::vector<std::uint32_t> bag;
        };

        std::unordered_map<std::uint64_t, Object> objects;
        std::unordered_map<std::uint32_t, Listener> listeners;
        std::unordered_map<int, Voice> voices;
        std::unordered_map<int, Sequence> sequences;
        std::unordered_map<std::uint64_t, Picks> picks;
        std::unordered_map<std::uint32_t, std::uint32_t> states;

        struct Ducking {
            float db = 0.0f; // Just now.
            float depth = 0.0f;
            float fadeIn = 0.0f;
        };

        std::unordered_map<std::uint32_t, Ducking> ducked;
        std::vector<Pending> pending;
        std::shared_ptr<const Catalogue> playingFrom = Current();
        int nextVoice = 1;
        int nextSequence = 1;
        std::uint32_t nextPlaying = 1;
        float outputRate = 1.0f;
        bool listenerMoved = true;
        double pumpedAt = 0.0;

        // Seeded at its first use: a static's start runs while Windows loads this module.
        std::mt19937& Random() {
            static std::mt19937 random{std::random_device{}()};
            return random;
        }

        float Spread(const Ranged& value) {
            if (value.min == 0.0f && value.max == 0.0f) return value.value;
            return value.value + std::uniform_real_distribution<float>(std::min(value.min, value.max), std::max(value.min, value.max))(Random());
        }

        // Wwise's filter amounts, 0 to 100, as cutoff frequencies, after Audiokinetic's table: a low-pass falls
        // in a straight line from 20 kHz to 7 kHz over the first 30, then evenly in octaves to 17 Hz at 100; a
        // high-pass of n cuts where a low-pass of 100 - n does.
        double LowCut(float amount) {
            const double value = std::clamp(amount, 0.0f, 100.0f);
            if (value <= 30.0) return 20000.0 - value * (13000.0 / 30.0);
            return 7000.0 * std::pow(17.0 / 7000.0, (value - 30.0) / 70.0);
        }

        double HighCut(float amount) {
            return LowCut(100.0f - amount);
        }

        constexpr std::uint8_t DistanceToListener = 1; // AkBuiltInParam.

        // A game parameter's value as an object has it set, else its default.
        float ParameterAt(std::uint32_t id, float distance, std::uint64_t object) {
            if (!playingFrom->parameters) return 0.0f;
            const auto found = playingFrom->parameters->find(id);
            if (found == playingFrom->parameters->end()) return 0.0f;
            if (found->second.builtIn == DistanceToListener) return distance;
            if (const auto on = objects.find(object); on != objects.end())
                if (const auto set = on->second.parameters.find(id); set != on->second.parameters.end()) return set->second;
            return found->second.value;
        }

        bool FollowsDistance(std::uint32_t id) {
            if (!playingFrom->parameters) return false;
            const auto found = playingFrom->parameters->find(id);
            return found != playingFrom->parameters->end() && found->second.builtIn == DistanceToListener;
        }

        void Add(Param param, float value, Mix& mix) {
            switch (param) {
                case Param::Volume:
                case Param::BusVolume:
                case Param::MakeUpGain:
                    mix.db += value;
                    return;
                case Param::Pitch:
                    mix.cents += value;
                    return;
                case Param::LowPass:
                    mix.lowPass += value;
                    return;
                case Param::HighPass:
                    mix.highPass += value;
                    return;
            }
        }

        float CrossfadeDb(const Curve& crossfade, float at) {
            const float gain = crossfade.At(at);
            return gain > 0.0f ? (std::max)(20.0f * std::log10(gain), Curve::Silent) : Curve::Silent;
        }

        // Curves on a game parameter add their value at its start value now; those on the distance wait for it.
        void AddRtpcs(const std::vector<Rtpc>& rtpcs, Voice& voice) {
            for (const auto& rtpc : rtpcs) {
                if (FollowsDistance(rtpc.parameter))
                    voice.moving.push_back({&rtpc.curve, rtpc.param, false});
                else
                    Add(rtpc.param, rtpc.curve.At(ParameterAt(rtpc.parameter, 0.0f, voice.object)), voice.mix);
            }
        }

        float Distance(const Vec& a, const Vec& b) {
            const float x = a.x - b.x;
            const float y = a.y - b.y;
            const float z = a.z - b.z;
            return std::sqrt(x * x + y * y + z * z);
        }

        // The mixer pans as WebAudio does, in a right-handed space; Wwise's is left-handed: the depth axis turns around.
        Vec Page(const Vec& v) {
            return {v.x, v.y, -v.z};
        }

        bool Heard(const Voice& voice, Object** object, const Listener** listener) {
            const auto found = objects.find(voice.object);
            if (found == objects.end()) return false;
            *object = &found->second;
            const std::uint32_t mask = found->second.listeners;
            std::uint32_t index = 0;
            while (index < 8 && !(mask & (1u << index)))
                ++index;
            const auto heard = listeners.find(index);
            *listener = heard == listeners.end() ? nullptr : &heard->second;
            return true;
        }

        // The voice spatialized for listener 1 only: the player keeps a second listener dead ahead for voice lines
        // that must not pan.
        bool Spatial(const Voice& voice, const Object& object) {
            return voice.threeD && (object.listeners & 2u);
        }

        SoundMixer::Mix MixerMix(const Voice& voice) {
            return {static_cast<float>(voice.sentGain), static_cast<float>(voice.sentRate), static_cast<float>(voice.sentLowCut), static_cast<float>(voice.sentHighCut), voice.sentAt.x, voice.sentAt.y, voice.sentAt.z};
        }

        void Send(int id, Voice& voice, bool force) {
            Object* object = nullptr;
            const Listener* listener = nullptr;
            if (!Heard(voice, &object, &listener)) return;

            Mix mix = voice.mix;
            const float distance = listener ? Distance(object->at, listener->at) : 0.0f;
            if (voice.threeD && voice.attenuation && listener) {
                constexpr std::size_t Volume = 0;
                constexpr std::size_t LowPass = 3;
                constexpr std::size_t HighPass = 4;
                const auto curveAt = [&](std::size_t slot) {
                    const auto index = voice.attenuation->use[slot];
                    const auto& curves = voice.attenuation->curves;
                    return index >= 0 && static_cast<std::size_t>(index) < curves.size() ? curves[index].At(distance) : 0.0f;
                };
                mix.db += curveAt(Volume);
                mix.lowPass += curveAt(LowPass);
                mix.highPass += curveAt(HighPass);
            }
            for (const auto& moving : voice.moving) {
                if (moving.crossfade)
                    mix.db += CrossfadeDb(*moving.curve, distance);
                else
                    Add(moving.param, moving.curve->At(distance), mix);
            }
            for (const auto bus : voice.buses) {
                if (const auto duck = ducked.find(bus); duck != ducked.end()) mix.db += duck->second.db;
            }
            const double gain = mix.db < playingFrom->volumeThreshold ? 0.0 : std::pow(10.0, mix.db / 20.0) * object->volume;
            const double rate = std::pow(2.0, mix.cents / 1200.0);
            const double lowCut = LowCut(mix.lowPass);
            const double highCut = HighCut(mix.highPass);
            const Vec at = Page(object->at);
            const bool moved = Distance(at, voice.sentAt) > 1.0f;
            const bool filtered = std::abs(lowCut - voice.sentLowCut) >= 1.0 || std::abs(highCut - voice.sentHighCut) >= 1.0;
            if (!force && std::abs(gain - voice.sentGain) < 1e-3 && rate == voice.sentRate && !filtered && !moved) return;
            voice.sentGain = gain;
            voice.sentRate = rate;
            voice.sentLowCut = lowCut;
            voice.sentHighCut = highCut;
            voice.sentAt = at;
            if (!force) SoundMixer::Update(id, MixerMix(voice));
        }

        void StopVoice(int id, Voice& voice, float fade) {
            voice.stopped = true;
            SoundMixer::Stop(id, fade);
        }

        bool Contains(const std::vector<std::uint32_t>& list, std::uint32_t id) {
            return std::find(list.begin(), list.end(), id) != list.end();
        }

        bool Contains(const Voice& voice, std::uint32_t node) {
            return Contains(voice.chain, node);
        }

        // Voices over a node's or a bus's instance limit give way to a new one, the oldest first.
        void Limit(const Voice& made) {
            const auto keepUnder = [](std::size_t most, auto under) {
                std::vector<int> playing;
                for (const auto& [id, voice] : voices) {
                    if (!voice.stopped && under(voice)) playing.push_back(id);
                }
                std::sort(playing.begin(), playing.end());
                for (std::size_t i = 0; i + most <= playing.size(); ++i)
                    StopVoice(playing[i], voices[playing[i]], 0.0f);
            };
            for (const auto id : made.chain) {
                const Node* node = Catalogue::Find(playingFrom->nodes, id);
                if (node && node->maxInstances) keepUnder(node->maxInstances, [id](const Voice& voice) { return Contains(voice, id); });
            }
            for (const auto id : made.buses) {
                const Bus* bus = Catalogue::Find(playingFrom->buses, id);
                if (bus && bus->maxInstances) keepUnder(bus->maxInstances, [id](const Voice& voice) { return Contains(voice.buses, id); });
            }
        }

        void PlayNode(std::uint32_t id, std::uint64_t object, std::uint32_t playing, double delay, float fadeIn, int sequence, int depth, const Blend& blend = {});

        // The bus the nearest node that names one routes to, and every bus above it, with their volumes and curves.
        void Route(Voice& voice) {
            std::uint32_t bus = 0;
            for (const auto id : voice.chain) {
                const Node* node = Catalogue::Find(playingFrom->nodes, id);
                if (node && node->bus) {
                    bus = node->bus;
                    break;
                }
            }
            for (const Bus* found = nullptr; bus && voice.buses.size() < MostNested; bus = found->parent) {
                found = Catalogue::Find(playingFrom->buses, bus);
                if (!found) return;
                voice.buses.push_back(bus);
                voice.mix.db += found->volume;
                AddRtpcs(found->rtpcs, voice);
            }
        }

        void StartSound(std::uint32_t id, const Node& sound, std::uint64_t object, std::uint32_t playing, double delay, float fadeIn, int sequence, const Blend& blend) {
            const auto medium = playingFrom->media.find(sound.medium);
            if (medium == playingFrom->media.end()) return;

            Voice voice;
            voice.object = object;
            voice.playing = playing;
            voice.sequence = sequence;
            // Mix properties and curves add up from the sound through its containers and actor-mixers; the nearest
            // that sets positioning decides it.
            bool positioned = false;
            std::uint32_t link = id;
            for (const Node* node = &sound; node && voice.chain.size() < MostNested;) {
                voice.chain.push_back(link);
                voice.mix.db += Spread(node->volume) + node->makeUpGain;
                voice.mix.cents += Spread(node->pitch);
                voice.mix.lowPass += Spread(node->lowPass);
                voice.mix.highPass += Spread(node->highPass);
                AddRtpcs(node->rtpcs, voice);
                delay += node->initialDelay;
                if (!positioned && node->positioningSet) {
                    positioned = true;
                    voice.threeD = node->threeD;
                    voice.attenuation = Catalogue::Find(playingFrom->attenuations, node->attenuation);
                }
                link = node->parent;
                node = link ? Catalogue::Find(playingFrom->nodes, link) : nullptr;
            }
            for (const auto& layer : blend) {
                if (layer.rtpcs) AddRtpcs(*layer.rtpcs, voice);
                if (!layer.crossfade) continue;
                if (FollowsDistance(layer.parameter))
                    voice.moving.push_back({layer.crossfade, Param::Volume, true});
                else
                    voice.mix.db += CrossfadeDb(*layer.crossfade, ParameterAt(layer.parameter, 0.0f, object));
            }
            Route(voice);

            Limit(voice);
            Fetch(*playingFrom, sound.medium);

            const int voiceId = nextVoice++;
            Send(voiceId, voice, true);
            SoundMixer::Start(voiceId, {sound.medium, delay, sound.loop, Spatial(voice, objects[object]), fadeIn, MixerMix(voice)});
            if (sequence) {
                if (const auto found = sequences.find(sequence); found != sequences.end()) ++found->second.voices;
            }
            voices.emplace(voiceId, std::move(voice));
        }

        std::uint32_t Pick(std::uint32_t id, const Node& node, std::uint64_t object) {
            if (node.playlist.empty()) return 0;
            Picks& place = picks[node.global ? std::uint64_t{id} : (std::uint64_t{id} ^ (object * 0x9E3779B97F4A7C15ull))];
            if (node.mode == 1) return node.playlist[place.next++ % node.playlist.size()].node;

            const auto avoided = [&place, &node](std::uint32_t item) {
                const std::size_t keep = std::min<std::size_t>(node.avoidRepeat, node.playlist.size() - 1);
                return std::find(place.recent.end() - std::min(keep, place.recent.size()), place.recent.end(), item) != place.recent.end();
            };
            std::uint32_t chosen = 0;
            if (node.randomMode == 1) {
                if (place.bag.empty()) {
                    for (const auto& item : node.playlist)
                        place.bag.push_back(item.node);
                }
                std::vector<std::size_t> open;
                for (std::size_t i = 0; i < place.bag.size(); ++i) {
                    if (!avoided(place.bag[i])) open.push_back(i);
                }
                const std::size_t index = open.empty() ? 0 : open[std::uniform_int_distribution<std::size_t>(0, open.size() - 1)(Random())];
                chosen = place.bag[index];
                place.bag.erase(place.bag.begin() + static_cast<std::ptrdiff_t>(index));
            } else {
                double total = 0.0;
                for (const auto& item : node.playlist)
                    total += avoided(item.node) ? 0.0 : std::max(item.weight, 1);
                double roll = std::uniform_real_distribution<double>(0.0, total)(Random());
                chosen = node.playlist.front().node;
                for (const auto& item : node.playlist) {
                    if (avoided(item.node)) continue;
                    chosen = item.node;
                    roll -= std::max(item.weight, 1);
                    if (roll <= 0.0) break;
                }
            }
            place.recent.push_back(chosen);
            if (place.recent.size() > 64) place.recent.erase(place.recent.begin());
            return chosen;
        }

        void PlayNext(int sequence);

        void StartSequence(std::uint32_t id, const Node& node, std::uint64_t object, std::uint32_t playing) {
            Sequence made;
            made.container = id;
            made.object = object;
            made.playing = playing;
            made.loopsLeft = node.loopCount;
            for (std::size_t i = 0; i < node.playlist.size(); ++i)
                made.items.push_back(node.mode == 1 ? node.playlist[i].node : Pick(id, node, object));
            const int sequence = nextSequence++;
            sequences.emplace(sequence, std::move(made));
            PlayNext(sequence);
        }

        void PlayNext(int sequence) {
            const auto found = sequences.find(sequence);
            if (found == sequences.end()) return;
            Sequence& playing = found->second;
            const Node* node = Catalogue::Find(playingFrom->nodes, playing.container);
            if (!node || playing.items.empty()) {
                sequences.erase(found);
                return;
            }
            if (playing.next >= playing.items.size()) {
                if (playing.loopsLeft == 1 || !playing.started) {
                    sequences.erase(found);
                    return;
                }
                if (playing.loopsLeft > 1) --playing.loopsLeft;
                playing.next = 0;
                playing.started = false;
                if (node->mode == 0) {
                    for (auto& item : playing.items)
                        item = Pick(playing.container, *node, playing.object);
                }
            }
            const std::uint32_t item = playing.items[playing.next++];
            const int before = nextVoice;
            PlayNode(item, playing.object, playing.playing, 0.0, 0.0f, sequence, 1);
            if (nextVoice != before) playing.started = true;
            // Trigger rate starts the next item on time, whether this one still plays or not.
            constexpr std::uint8_t TriggerRate = 5;
            if (node->transitionMode == TriggerRate)
                pending.push_back({SoundMixer::Now() + node->transitionTime, playing.object, playing.playing, nullptr, sequence});
            else if (nextVoice == before)
                PlayNext(sequence);
        }

        // A voice of a sequence ended: once its item is over, the next one starts, after the delay transition's gap.
        void SequenceVoiceEnded(int sequence) {
            const auto found = sequences.find(sequence);
            if (found == sequences.end() || --found->second.voices > 0) return;
            const Node* node = Catalogue::Find(playingFrom->nodes, found->second.container);
            constexpr std::uint8_t TriggerRate = 5;
            constexpr std::uint8_t DelayTransition = 3;
            if (!node || node->transitionMode == TriggerRate) return;
            const double gap = node->transitionMode == DelayTransition ? node->transitionTime : 0.0;
            pending.push_back({SoundMixer::Now() + gap, found->second.object, found->second.playing, nullptr, sequence});
        }

        void PlayNode(std::uint32_t id, std::uint64_t object, std::uint32_t playing, double delay, float fadeIn, int sequence, int depth, const Blend& blend) {
            const Node* node = Catalogue::Find(playingFrom->nodes, id);
            if (!node || depth > MostNested) return;
            switch (node->kind) {
                case Kind::Sound:
                    StartSound(id, *node, object, playing, delay, fadeIn, sequence, blend);
                    return;
                case Kind::RandomSequence:
                    if (node->continuous && !sequence) {
                        StartSequence(id, *node, object, playing);
                    } else if (const auto chosen = Pick(id, *node, object)) {
                        PlayNode(chosen, object, playing, delay, fadeIn, sequence, depth + 1, blend);
                    }
                    return;
                case Kind::Switch: {
                    const auto& set = node->byState ? states : objects[object].switches;
                    const auto state = set.find(node->switchGroup);
                    const std::uint32_t wanted = state == set.end() ? node->defaultState : state->second;
                    const auto chosen = std::find_if(node->cases.begin(), node->cases.end(), [wanted](const SwitchCase& entry) { return entry.state == wanted; });
                    if (chosen == node->cases.end()) return;
                    for (const auto child : chosen->nodes)
                        PlayNode(child, object, playing, delay, fadeIn, sequence, depth + 1, blend);
                    return;
                }
                case Kind::Layer:
                    // Every child plays, each under the layers that list it: a weapon's near and far shots fade
                    // into each other with distance.
                    for (const auto child : node->children) {
                        Blend under = blend;
                        for (const auto& layer : node->layers) {
                            for (const auto& [listed, curve] : layer.children) {
                                if (listed == child) under.push_back({layer.crossfade, layer.crossfade ? &curve : nullptr, &layer.rtpcs});
                            }
                        }
                        PlayNode(child, object, playing, delay, fadeIn, sequence, depth + 1, under);
                    }
                    return;
                default:
                    return;
            }
        }

        bool Under(std::uint32_t node, std::uint32_t above) {
            for (int depth = 0; node && depth < MostNested; ++depth) {
                if (node == above) return true;
                const Node* found = Catalogue::Find(playingFrom->nodes, node);
                node = found ? found->parent : 0;
            }
            return false;
        }

        // Stops what an action or call names: all voices, a game object's, a playing ID's or a node's.
        // A stopped voice's container sequence stops with it rather than going on to its next item, and so does a
        // sequence between two items or a play still waiting out its delay, which have no voice: `matches` gets
        // their node instead.
        template<class Matches>
        void StopWhere(Matches matches, float fade) {
            std::unordered_set<int> ended;
            for (auto& [id, voice] : voices) {
                if (!matches(voice.object, voice.playing, &voice, 0u)) continue;
                StopVoice(id, voice, fade);
                if (voice.sequence) ended.insert(voice.sequence);
            }
            std::erase_if(pending, [&](const Pending& waiting) {
                if (waiting.sequence && ended.contains(waiting.sequence)) return true;
                std::uint32_t node = 0;
                if (const auto found = sequences.find(waiting.sequence); found != sequences.end())
                    node = found->second.container;
                else if (waiting.action && (waiting.action->type >> 8) == PlayAction)
                    node = waiting.action->target;
                return matches(waiting.object, waiting.playing, nullptr, node);
            });
            std::erase_if(sequences, [&](const auto& entry) { return ended.contains(entry.first) || matches(entry.second.object, entry.second.playing, nullptr, entry.second.container); });
        }

        std::uint32_t Post(std::uint32_t event, std::uint64_t object, std::uint32_t playing, int depth);

        void Act(const Action& action, std::uint64_t object, std::uint32_t playing, int depth) {
            const std::uint8_t kind = action.type >> 8;
            const std::uint8_t scope = action.type & 0xFF;
            switch (kind) {
                case PlayAction:
                    PlayNode(action.target, object, playing, 0.0, Spread(action.fade), 0, 0);
                    return;
                case StopAction: {
                    const bool onObject = scope == 0x03 || scope == 0x05 || scope == 0x09;
                    const bool everything = scope == 0x04 || scope == 0x05 || scope == 0x08 || scope == 0x09;
                    const std::uint32_t target = action.target;
                    StopWhere(
                        [=](std::uint64_t on, std::uint32_t, const Voice* voice, std::uint32_t node) {
                            if (onObject && on != object) return false;
                            return everything || (voice ? Contains(*voice, target) : Under(node, target));
                        },
                        Spread(action.fade));
                    return;
                }
                case SetSwitchAction:
                    objects[object].switches[action.group] = action.state;
                    return;
                case SetStateAction:
                    states[action.group] = action.state;
                    return;
                case BreakAction:
                    for (const auto& [id, voice] : voices) {
                        if (voice.object == object && Contains(voice, action.target)) SoundMixer::EndLoop(id);
                    }
                    return;
                case PlayEventAction:
                    Post(action.target, object, playing, depth + 1);
                    return;
                default:
                    return;
            }
        }

        std::uint32_t Post(std::uint32_t event, std::uint64_t object, std::uint32_t playing, int depth) {
            const auto* actions = Catalogue::Find(playingFrom->events, event);
            if (!actions || depth > MostNested) return 0;
            for (const auto id : *actions) {
                const Action* action = Catalogue::Find(playingFrom->actions, id);
                if (!action) continue;
                const double delay = Spread(action->delay);
                if (delay > 0.0) {
                    pending.push_back({SoundMixer::Now() + delay, object, playing, action, 0});
                } else {
                    Act(*action, object, playing, depth);
                }
            }
            return playing;
        }

        // --- The engine's calls ---

        bool IsInitialized() {
            return true;
        }

        int RegisterObject(std::uint64_t object, std::uint32_t heardBy) {
            objects[object].listeners = heardBy;
            return WwiseApi::AkSuccess;
        }

        int UnregisterObject(std::uint64_t object) {
            StopWhere([object](std::uint64_t on, std::uint32_t, const Voice*, std::uint32_t) { return on == object; }, 0.0f);
            objects.erase(object);
            return WwiseApi::AkSuccess;
        }

        Listener ListenerOf(const WwiseApi::Transform& where) {
            return {{where[6], where[7], where[8]}, {where[0], where[1], where[2]}, {where[3], where[4], where[5]}};
        }

        int SetPosition(std::uint64_t object, const WwiseApi::Transform& where) {
            objects[object].at = {where[6], where[7], where[8]};
            return WwiseApi::AkSuccess;
        }

        int SetListenerPosition(const WwiseApi::Transform& where, std::uint32_t listener) {
            listeners[listener] = ListenerOf(where);
            listenerMoved = listenerMoved || listener == 1;
            return WwiseApi::AkSuccess;
        }

        std::uint32_t PostEvent(std::uint32_t event, std::uint64_t object, std::uint32_t, void*, void*, std::uint32_t, void*, std::uint32_t) {
            playingFrom = Current();
            if (!Catalogue::Find(playingFrom->events, event)) return 0;
            objects.try_emplace(object);
            return Post(event, object, nextPlaying++, 0);
        }

        int SetSwitch(std::uint32_t group, std::uint32_t state, std::uint64_t object) {
            objects[object].switches[group] = state;
            return WwiseApi::AkSuccess;
        }

        void StopAll(std::uint64_t object) {
            StopWhere([object](std::uint64_t on, std::uint32_t, const Voice*, std::uint32_t) { return on == object; }, 0.0f);
        }

        void StopPlaying(std::uint32_t playing, std::int32_t fadeMs, int) {
            StopWhere([playing](std::uint64_t, std::uint32_t id, const Voice*, std::uint32_t) { return id == playing; }, static_cast<float>(fadeMs) / 1000.0f);
        }

        int SetVolume(std::uint64_t object, float volume) {
            objects[object].volume = volume;
            return WwiseApi::AkSuccess;
        }

        // Taken by the posts that follow; voices already playing keep their mix.
        int SetParameter(std::uint32_t parameter, float value, std::uint64_t object, std::int32_t, int, bool) {
            objects[object].parameters[parameter] = value;
            return WwiseApi::AkSuccess;
        }

        int PoolStatsOf(int, WwiseApi::PoolStats* stats) {
            *stats = {1u << 30, 0, 1u << 30, 0, 0, 0};
            return WwiseApi::AkSuccess;
        }

        int QueryObjects(std::uint32_t event, std::uint32_t& count, WwiseApi::ObjectInfo* out) {
            const auto from = Current();
            const auto* actions = Catalogue::Find(from->events, event);
            if (!actions) return 0;
            std::uint32_t written = 0;
            for (const auto id : *actions) {
                const Action* action = Catalogue::Find(from->actions, id);
                const Node* node = action && (action->type >> 8) == PlayAction ? Catalogue::Find(from->nodes, action->target) : nullptr;
                if (!node || written >= count) continue;
                out[written++] = {action->target, node->parent, 0};
            }
            count = written;
            return WwiseApi::AkSuccess;
        }

        int Positioning(std::uint32_t id, WwiseApi::PositioningInfo& info) {
            const auto from = Current();
            const Node* node = Catalogue::Find(from->nodes, id);
            if (!node) return 0;
            for (int depth = 0; node && depth < MostNested && !node->positioningSet; ++depth)
                node = Catalogue::Find(from->nodes, node->parent);
            info = {};
            info.spatialized = node && node->threeD;
            info.attenuated = info.spatialized && node->attenuation && Catalogue::Find(from->attenuations, node->attenuation);
            return WwiseApi::AkSuccess;
        }

        // A bus that has voices playing through it ducks the buses it names, each fading to its duck and back
        // over the bus's fade times.
        void Duck(double seconds) {
            std::unordered_map<std::uint32_t, const WwiseBank::Duck*> wanted;
            for (const auto& [id, voice] : voices) {
                if (voice.stopped) continue;
                for (const auto busId : voice.buses) {
                    const Bus* bus = Catalogue::Find(playingFrom->buses, busId);
                    if (!bus) continue;
                    for (const auto& duck : bus->ducks) {
                        auto& deepest = wanted[duck.bus];
                        if (!deepest || duck.volume < deepest->volume) deepest = &duck;
                    }
                }
            }
            for (const auto& [bus, duck] : wanted) {
                Ducking& ducking = ducked[bus];
                ducking.depth = duck->volume;
                ducking.fadeIn = duck->fadeIn;
                ducking.db = duck->fadeOut > 0.0f ? (std::max)(duck->volume, ducking.db - std::abs(duck->volume) * static_cast<float>(seconds) / duck->fadeOut) : duck->volume;
            }
            for (auto it = ducked.begin(); it != ducked.end();) {
                Ducking& ducking = it->second;
                if (!wanted.contains(it->first)) ducking.db = ducking.fadeIn > 0.0f ? (std::min)(0.0f, ducking.db + std::abs(ducking.depth) * static_cast<float>(seconds) / ducking.fadeIn) : 0.0f;
                it = ducking.db >= 0.0f ? ducked.erase(it) : std::next(it);
            }
        }

        const int defaultPool = 0;

    } // namespace

    WwiseApi::Wwise Engine() {
        WwiseApi::Wwise made;
        made.isInitialized = IsInitialized;
        made.registerObject = RegisterObject;
        made.unregisterObject = UnregisterObject;
        made.setPosition = SetPosition;
        made.setListenerPosition = SetListenerPosition;
        made.postEvent = PostEvent;
        made.setSwitch = SetSwitch;
        made.stopAll = StopAll;
        made.stopPlaying = StopPlaying;
        made.setVolume = SetVolume;
        made.setParameter = SetParameter;
        made.poolStats = PoolStatsOf;
        made.defaultPool = &defaultPool;
        made.loadBank = LoadBank;
        made.unloadBank = UnloadBank;
        made.queryObjects = QueryObjects;
        made.positioning = Positioning;
#ifndef _WIN32
        made.prefetch = Prefetch;
#endif
        return made;
    }

    void SetOutputRate(float rate) {
        if (rate == outputRate) return;
        outputRate = rate;
        SoundMixer::SetRate(rate);
    }

    void Pump() {
#ifndef _WIN32
        std::vector<Arrival> arrived;
        {
            std::scoped_lock hold(fetchLock);
            arrived.swap(arrivals);
        }
        for (const auto& arrival : arrived)
            SoundMixer::PutMedium(arrival.medium, arrival.bytes);
#endif

        playingFrom = Current();
        const double now = SoundMixer::Now();
        std::vector<Pending> due;
        std::erase_if(pending, [now, &due](const Pending& waiting) {
            if (waiting.at > now) return false;
            due.push_back(waiting);
            return true;
        });
        for (const auto& waiting : due) {
            if (waiting.action) {
                Act(*waiting.action, waiting.object, waiting.playing, 0);
            } else {
                PlayNext(waiting.sequence);
            }
        }

        static std::vector<int> ended;
        SoundMixer::TakeEnded(ended);
        for (const int id : ended) {
            const auto found = voices.find(id);
            if (found == voices.end()) continue;
            const int sequence = found->second.sequence;
            voices.erase(found);
            if (sequence) SequenceVoiceEnded(sequence);
        }

        if (const auto heard = listeners.find(1); heard != listeners.end() && listenerMoved) {
            listenerMoved = false;
            const Vec at = Page(heard->second.at);
            const Vec front = Page(heard->second.front);
            const Vec top = Page(heard->second.top);
            SoundMixer::SetListener({at.x, at.y, at.z}, {front.x, front.y, front.z}, {top.x, top.y, top.z});
        }
        Duck(now - std::exchange(pumpedAt, now));
        for (auto& [id, voice] : voices)
            Send(id, voice, false);
    }

#ifdef _WIN32
    void Reset() {
        objects.clear();
        listeners.clear();
        voices.clear();
        sequences.clear();
        picks.clear();
        states.clear();
        ducked.clear();
        pending.clear();
        pumpedAt = 0.0;
        {
            std::scoped_lock hold(banksLock);
            loaded.clear();
            Rebuild();
        }
        playingFrom = Current();
        SoundMixer::Reset();
    }
#endif

} // namespace MatchLedger::SoundEngine
