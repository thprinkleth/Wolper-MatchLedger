#include "Audio/MatchLedgerSoundPlayer.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xaudio2.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Audio/MatchLedgerSoundBanks.h"
#include "Audio/MatchLedgerSoundEngine.h"
#include "Audio/MatchLedgerSoundMixer.h"
#include "Audio/MatchLedgerSoundNames.h"
#include "Audio/MatchLedgerWwiseApi.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerMath.h"
#include "src/Platform/Ticks.h"
#ifdef _WIN32
#include "Capture/MatchLedgerGameReads.h"
#include "src/Game/GameContext.h"
#include "src/Hooks/DetourTransaction.h"
#endif

namespace MatchLedger::SoundPlayer {

    namespace {

        using WwiseApi::ObjectInfo;
        using WwiseApi::PoolStats;
        using WwiseApi::PositioningInfo;
        using WwiseApi::Wwise;

        // --- Wwise binding, pool checks, and playback scheduling ---

        // Leave a tenth of Wwise's default pool free so the game's own posts do not fail.
        constexpr double MostOfPoolUsed = 0.9;
        // Stop loading banks with a quarter of the default pool free.
        constexpr double MostOfPoolForBanks = 0.75;
        constexpr int NewPool = -1;
        constexpr std::uint64_t PoolCheckMs = 500;
        constexpr double SwitchesLookBack = 10.0;
        constexpr double StalePoint = 1.0;
        // Max distance from a player's track point for an emitter to stay attached to that player.
        constexpr float CarriedReach = 300.0f;
        constexpr int LinearCurve = 4;
        constexpr std::uint64_t BanksCheckMs = 10000;
        // Quantize volume updates so fades do not issue SetVolume on every emitter every frame.
        constexpr float VolumeSteps = 128.0f;
        constexpr std::uint32_t GameListener = 0;
        // AkChannelConfig: 2 channels, standard, front left and right.
        constexpr std::uint32_t StereoChannels = 2 | (1u << 8) | (3u << 12);

        using Runner = std::function<void(std::function<void()>)>;
        using FileRunner = std::function<void(GameFiles::Job)>;

#ifdef _WIN32
        Wwise GameWwise() {
            const HMODULE game = WwiseApi::GameModule();
            if (!game) return {};

            Wwise wwise;
            const auto find = [game]<class T>(T& to, const char* name) { to = WwiseApi::FindExport<T>(game, name); };
            find(wwise.isInitialized, "?IsInitialized@SoundEngine@AK@@YA_NXZ");
            find(wwise.registerObject, "?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_KK@Z");
            find(wwise.unregisterObject, WwiseApi::Exports::UnregisterGameObj);
            find(wwise.setPosition, WwiseApi::Exports::SetPosition);
            find(wwise.setListenerPosition, "?SetListenerPosition@SoundEngine@AK@@YA?AW4AKRESULT@@AEBVAkTransform@@K@Z");
            find(wwise.postEvent, "?PostEvent@SoundEngine@AK@@YAKK_KKP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXKPEAUAkExternalSourceInfo@@K@Z");
            find(wwise.setSwitch, "?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@KK_K@Z");
            find(wwise.stopAll, WwiseApi::Exports::StopAll);
            find(wwise.stopPlaying, WwiseApi::Exports::StopPlayingID);
            find(wwise.setVolume, "?SetGameObjectOutputBusVolume@SoundEngine@AK@@YA?AW4AKRESULT@@_KM@Z");
            find(wwise.setParameter, "?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@KM_KJW4AkCurveInterpolation@@_N@Z");
            find(wwise.setListenerSpatialization, "?SetListenerSpatialization@SoundEngine@AK@@YA?AW4AKRESULT@@K_NUAkChannelConfig@@PEAM@Z");
            find(wwise.poolStats, "?GetPoolStats@MemoryMgr@AK@@YA?AW4AKRESULT@@JAEAUPoolStats@12@@Z");
            find(wwise.defaultPool, "?g_DefaultPoolId@@3JA");
            find(wwise.loadBank, "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_WJAEAK@Z");
            find(wwise.unloadBank, "?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_WPEBXP6AXK1W43@JPEAX@Z3@Z");
            find(wwise.queryObjects, "?QueryAudioObjectIDs@Query@SoundEngine@AK@@YA?AW4AKRESULT@@KAEAKPEAUAkObjectInfo@@@Z");
            find(wwise.positioning, "?GetPositioningInfo@Query@SoundEngine@AK@@YA?AW4AKRESULT@@KAEAUAkPositioningInfo@@@Z");
            return wwise;
        }
#else
        Wwise GameWwise() {
            return SoundEngine::Engine();
        }
#endif

        bool PoolWithinLimit(const Wwise& wwise, double maxFraction) {
            if (!wwise.poolStats || !wwise.defaultPool) return false;
            PoolStats stats{};
            return wwise.poolStats(*wwise.defaultPool, &stats) == WwiseApi::AkSuccess && stats.reserved > 0 && stats.used <= stats.reserved * maxFraction;
        }

        Math::Vec3 ToVec3(const Position& p) {
            return {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        }

        void ToWwise(const Position& v, float* out) {
            out[0] = static_cast<float>(-v.x);
            out[1] = static_cast<float>(v.z);
            out[2] = static_cast<float>(v.y);
        }

        void TransformOf(const Position& where, const Position& forward, const Position& up, WwiseApi::Transform& out) {
            ToWwise(forward, out);
            ToWwise(up, out + 3);
            ToWwise(where, out + 6);
        }

        const TrackRecord* PlayerAt(const Streams& streams, std::uint8_t slot, double clock) {
            if (slot >= streams.PlayerIds().size()) return nullptr;
            const auto* point = LastAt(streams.Of(slot).tracks.View(), static_cast<float>(clock));
            return point && clock - point->at <= StalePoint ? point : nullptr;
        }

        std::optional<float> HealthPercentAt(const Streams& streams, std::uint8_t slot, double clock) {
            if (slot >= streams.PlayerIds().size()) return std::nullopt;
            const auto* vitals = LastAt(streams.Of(slot).vitals.View(), static_cast<float>(clock));
            if (!vitals || !vitals->maxHealth) return std::nullopt;
            return 100.0f * vitals->health / vitals->maxHealth;
        }

        // TgPawn.PlayTakeHit's fallbacks where the damage type names no alert: the pawn's own, which native code sets.
        std::uint32_t PawnTakeHit() {
            static const std::uint32_t id = SoundCapture::NameId(L"pc_shared_damagealert_1p_play");
            return id;
        }

        std::uint32_t PawnTakeHeadShot() {
            static const std::uint32_t id = SoundCapture::NameId(L"pc_shared_damagealert_headshot_play");
            return id;
        }

        template<class Record>
        std::size_t IndexAfter(std::span<const Record> records, double moment) {
            const auto at = static_cast<float>(moment);
            return static_cast<std::size_t>(std::upper_bound(records.begin(), records.end(), at, [](float when, const Record& record) { return when < record.at; }) - records.begin());
        }

        struct SoundStep {
            bool stopAll = false;
            bool restoreSwitches = false;
            std::size_t first = 0;
            std::size_t last = 0;
            double from = 0.0;
            double to = 0.0;
        };

        // Decides which records [first, last) in (from, to] start on each frame; pauses, jumps, or
        // switching recordings stop everything and restart cleanly from the new clock.
        class SoundSchedule {
        public:
            static constexpr double LongestStep = 0.3;
            static constexpr std::size_t MostInStep = 256;

            SoundStep Advance(std::span<const SoundRecord> records, const void* identity, double clock, bool running) {
                SoundStep step;
                if (identity != identity_) {
                    step.stopAll = running_;
                    identity_ = identity;
                    running_ = false;
                }

                const bool continuous = running_ && running && clock >= clock_ && clock - clock_ <= LongestStep;
                if (!continuous) {
                    step.stopAll = step.stopAll || running_;
                    step.restoreSwitches = running;
                    running_ = running;
                    clock_ = clock;
                    return step;
                }

                step.last = IndexAfter(records, clock);
                // A recording can be a stranger's, with any number of sounds in one moment. Each is a call into
                // the game's sound engine, so only the newest of a step are made.
                step.first = (std::max)(IndexAfter(records, clock_), step.last - (std::min)(step.last, MostInStep));
                step.from = clock_;
                step.to = clock;
                clock_ = clock;
                return step;
            }

            bool Running() const {
                return running_;
            }

        private:
            const void* identity_ = nullptr;
            double clock_ = 0.0;
            bool running_ = false;
        };

        // --- Playback engine ---

        class Player {
        public:
            // What the runners are given holds the player, which has to outlive it.
            Player(Wwise wwise, Runner runAside, FileRunner readFiles, std::filesystem::path cooked) : wwise_(wwise), runAside_(std::move(runAside)), readFiles_(std::move(readFiles)), cooked_(std::move(cooked)) {}

            Player(const Player&) = delete;
            Player& operator=(const Player&) = delete;

            void Play(const Streams& streams, const void* identity, double clock, bool running, const Listener& listener, const Hearing& hearing, float volume, bool loadBanks = false);
            void PrepareVoiceBank(std::uint32_t event, bool loadBanks);
            bool PlayVoice(std::uint64_t token, std::uint32_t event, float volume, bool loadBanks);
            void StopVoice(std::uint64_t token = 0);
            void Stop();
            void Release();
            void DropBanks();
            void UnloadUnwanted();
            void GameLoadsBank(const wchar_t* name);
            void SetScreenSounds(const SoundBanks::ScreenSounds& sounds);

            // With 32, a teamfight took the emitter of half of one Io's heal loops before they ended; with 64, none.
            // 64 still cut short 1 to 5% of a match's voice lines, 192 next to none, but in game every emitter takes
            // room in the game's own Wwise.
#ifdef _WIN32
            static constexpr std::size_t Emitters = 64;
#else
            static constexpr std::size_t Emitters = 192;
#endif
            static constexpr std::uint32_t ListenerIndex = 1;
            static constexpr std::uint32_t VoiceListenerIndex = 2;
            static constexpr std::size_t Objects = Emitters + 2;

            static std::uint64_t EmitterObject(std::size_t index) {
                return 0x574C534E00000000ull + index;
            }

            static std::uint64_t ScreenObject() {
                return EmitterObject(Emitters);
            }

            static std::uint64_t VoiceObject() {
                return EmitterObject(Emitters + 1);
            }

        private:
            static constexpr std::uint32_t NoRecord = UINT32_MAX;

            struct Emitter {
                std::uint16_t source = NoSoundSource;
                std::uint8_t player = NoStreamPlayer;
                bool global = false;
                bool mapped = false;
                std::uint64_t lastUsed = 0;
                std::uint32_t lastRecord = NoRecord; // The latest of its source's records played through.
                Position at;
                bool placed = false;
                bool follows = true;
            };

            struct EventFacts {
                std::unordered_set<std::uint32_t> heardAnywhere;
                std::unordered_map<std::uint32_t, std::uint32_t> firstPerson; // Third-person to first-person one-shot "_play" events.
                // Events only the recording player hears, by name, for recordings that predate marking them so.
                std::unordered_set<std::uint32_t> ownScreen;
            };

            // Game parameter values last set on an object; Wwise drops them when the object is unregistered.
            struct Tuned {
                float health = -1.0f;
                float burst = -1.0f;
                float damageTaken = -1.0f;
            };

            // A match followed live gains sounds all the time, and with them events of banks not loaded yet.
            enum class BanksIn {
                None,
                First, // Those of the sounds the recording was opened with, which is enough to play.
                All
            };

            // The events of a recording's sounds, in the order first heard.
            struct BankEvents {
                const void* identity = nullptr;
                std::size_t sounds = 0; // Read so far.
                std::size_t sides = 0;
                SoundRecord lastSound{};
                std::vector<std::uint32_t> events;
                std::unordered_set<std::uint32_t> known;
            };

            bool Ready() const;
            bool PoolHasRoom();
            bool Register();
            void Silence();
            void Unmap(std::size_t index);
            void LearnSourceOrder(std::span<const SoundRecord> records, const void* identity);
            std::uint32_t NextUse(const Emitter& emitter, std::size_t now) const;
            std::size_t EmitterFor(const SoundRecord& record, std::size_t recordIndex);
            void PlaceObject(std::uint64_t object, Position& lastAt, bool& placed, const Position& where);
            void Place(std::size_t index, const Position& where);
            void LearnOwnSources(const Streams& streams, std::span<const SoundRecord> records);
            std::uint32_t EventFor(const Streams& streams, const SoundRecord& record, std::size_t index, const Hearing& hearing);
            void Act(const Streams& streams, const SoundRecord& record, std::size_t recordIndex, const Hearing& hearing, double clock);
            void Follow(const Streams& streams, const Listener& listener, double clock);
            void HitSounds(const Streams& streams, const Hearing& hearing, double from, double to);
            void FeelDamage(float at, float amount, std::optional<float> health);
            void Tune(const Streams& streams, std::size_t index, double clock);
            void LearnTakeHits(std::span<const CombatRecord> combat);

            bool ReadBankEvents(const Streams& streams);
            BanksIn LoadedBanks(const Streams& streams, const void* identity, bool loadBanks);
            void WantBanks(std::vector<std::uint32_t> events, bool opens);
            void LoadBanks(std::uint64_t wanted, std::uint64_t opened, const std::vector<std::uint32_t>& events);
            bool VoiceBankReady(std::uint32_t event, bool loadBanks);
            void WantVoiceBanks(std::uint32_t event);
            void LoadVoiceBanks(std::uint64_t wanted, std::uint32_t event);
            void LoadMissingBanks();
            bool LearnEvents(std::span<const SoundRecord> records, const void* identity, const Hearing& hearing, bool banksReady);
            void ReadEventFacts(const std::vector<std::uint32_t>& recorders);

            Wwise wwise_;
            Runner runAside_;
            FileRunner readFiles_;
            std::filesystem::path cooked_;
            SoundSchedule schedule_;
            std::uint8_t eyes_ = NoStreamPlayer;
            std::uint8_t recorder_ = NoStreamPlayer;

            // Bank loading state shared between presentation, runner, and game threads.
            BankEvents banksFor_;
            std::uint64_t banksOpened_ = 0; // What banksWanted_ was for the recording's first banks.
            std::atomic<std::uint64_t> banksWanted_{0};
            std::atomic<std::uint64_t> banksDone_{0};
            std::uint32_t voiceBankEvent_ = 0;
            std::atomic<std::uint64_t> voiceBanksWanted_{0};
            std::atomic<std::uint64_t> voiceBanksDone_{0};
            std::uint64_t banksCheckedAt_ = 0;
            std::atomic<bool> banksChecking_{false};
            std::mutex indexLock_;
            std::optional<SoundBanks::Index> index_;
            std::mutex loadLock_;
            std::mutex banksLock_;
            std::vector<std::wstring> loadedBanks_;
            std::vector<std::wstring> wantedBanks_;
            std::uint64_t wantedBanksOpened_ = 0; // The banksOpened_ they are for.
            std::vector<std::wstring> voiceBanks_;
            std::wstring loadingBank_;
            bool loadingTaken_ = false;
            std::atomic<bool> unloadDue_{false};

            // Emitter pool state (presentation thread).
            std::array<Emitter, Emitters> emitters_{};
            std::unordered_map<std::uint16_t, std::size_t> bySource_;
            // By record, the next record of the same source (NoRecord for none), for the records read so far.
            const void* sourceOrderOf_ = nullptr;
            std::vector<std::uint32_t> nextOfSource_;
            std::unordered_map<std::uint16_t, std::uint32_t> lastOfSource_;
            std::unordered_map<std::uint32_t, std::uint32_t> playing_; // Recorded playing ID -> our playing ID.
            std::unordered_set<std::uint16_t> ownSources_;

            // Shared event metadata written on the runner thread.
            std::mutex everyonesLock_;
            std::shared_ptr<const std::vector<std::uint32_t>> everyones_;
            std::shared_ptr<const SoundBanks::ScreenSounds> screenSounds_;
            std::shared_ptr<const std::map<int, SoundBanks::TakeHitSounds>> takeHits_; // By the device that dealt the hit.
            bool everyonesAsked_ = false;
            std::unordered_set<int> takeHitsAsked_;
            const CombatRecord* takeHitsOf_ = nullptr;
            std::size_t takeHitsRead_ = 0;
            float damageTaken_ = 0.0f;
            float healthBurst_ = 100.0f;
            float damageTakenUntil_ = 0.0f;
            std::array<Tuned, Emitters + 1> tuned_{}; // Emitters, then the screen object.
            bool screenPlaced_ = false;
            Position screenAt_;
            std::uint64_t voiceToken_ = 0;
            bool voicePosted_ = false;

            std::mutex factsLock_;
            std::shared_ptr<const EventFacts> facts_;
            EventFacts factsMade_; // Runner thread only.
            std::uint64_t namesReadAt_ = 0;
            std::unordered_set<std::uint32_t> factsAsked_;
            std::vector<std::uint32_t> factsWanted_;
            bool namesWanted_ = false;
            std::atomic<bool> factsBusy_{false};
            const SoundRecord* factsOf_ = nullptr;
            std::size_t factsRead_ = 0;
            const void* factsIdentity_ = nullptr;
            bool factsIn_ = false;

            const Streams* ownSourcesOf_ = nullptr;
            std::size_t ownSidesRead_ = 0;
            SoundSideRecord ownLastSide_{};
            bool registered_ = false;
            bool listenerPlaced_ = false;
            float volume_ = -1.0f;
            std::uint64_t uses_ = 0;
            std::uint64_t poolCheckedAt_ = 0;
            bool poolHasRoom_ = true;
            WwiseApi::Transform listenerAt_{};
        };

        bool Player::Ready() const {
            const auto& w = wwise_;
            return w.isInitialized && w.registerObject && w.unregisterObject && w.setPosition && w.setListenerPosition && w.postEvent && w.setSwitch && w.stopAll && w.stopPlaying && w.setVolume && w.poolStats && w.defaultPool && w.isInitialized();
        }

        bool Player::PoolHasRoom() {
            const std::uint64_t now = Platform::TickMs();
            if (poolCheckedAt_ && now - poolCheckedAt_ < PoolCheckMs) return poolHasRoom_;
            poolCheckedAt_ = now;
            poolHasRoom_ = PoolWithinLimit(wwise_, MostOfPoolUsed);
            return poolHasRoom_;
        }

        bool Player::Register() {
            if (registered_) return true;
            if (!PoolHasRoom()) return false;

            for (std::size_t index = 0; index <= Emitters; ++index)
                wwise_.registerObject(EmitterObject(index), 1u << ListenerIndex);

            // Keep VoiceObject on its own fixed listener, dead ahead at unit distance, so 3D-spatialized
            // champion VOX never pan left/right as the intro or replay camera moves.
            wwise_.registerObject(VoiceObject(), 1u << VoiceListenerIndex);
            WwiseApi::Transform voiceListener{};
            TransformOf({0, 0, 0}, {1, 0, 0}, {0, 0, 1}, voiceListener);
            wwise_.setListenerPosition(voiceListener, VoiceListenerIndex);
            WwiseApi::Transform voiceEmitter{};
            TransformOf({1, 0, 0}, {-1, 0, 0}, {0, 0, 1}, voiceEmitter);
            wwise_.setPosition(VoiceObject(), voiceEmitter);

            registered_ = true;
            screenPlaced_ = false;
            volume_ = -1.0f;
            for (auto& emitter : emitters_)
                emitter.placed = false;
            tuned_ = {};
            listenerPlaced_ = false;
            return true;
        }

        void Player::Unmap(std::size_t index) {
            auto& emitter = emitters_[index];
            if (emitter.mapped && emitter.source != NoSoundSource) bySource_.erase(emitter.source);
            emitter.mapped = false;
            emitter.source = NoSoundSource;
        }

        void Player::Silence() {
            if (registered_) {
                wwise_.stopAll(ScreenObject());
                for (std::size_t index = 0; index < Emitters; ++index) {
                    if (emitters_[index].mapped) wwise_.stopAll(EmitterObject(index));
                }
            }

            for (std::size_t index = 0; index < Emitters; ++index)
                Unmap(index);
            bySource_.clear();
            playing_.clear();
        }

        void Player::Stop() {
            if (Ready()) Silence();
            StopVoice();
            schedule_ = {};
        }

        void Player::DropBanks() {
            if (banksFor_.identity) {
                banksFor_ = {};
                WantBanks({}, true);
            }
            if (voiceBankEvent_) {
                voiceBankEvent_ = 0;
                WantVoiceBanks(0);
            }
        }

        void Player::Release() {
            Stop();
            DropBanks();
            if (!registered_ || !Ready()) return;

            for (std::size_t index = 0; index < Objects; ++index)
                wwise_.unregisterObject(EmitterObject(index));
            registered_ = false;
        }

        // Reads the events of sounds not read yet into banksFor_. Returns whether there were new ones.
        bool Player::ReadBankEvents(const Streams& streams) {
            const auto want = [this](std::uint32_t event) {
                if (banksFor_.known.insert(event).second) banksFor_.events.push_back(event);
            };
            const std::size_t before = banksFor_.events.size();
            const auto records = streams.Sounds().View();
            for (; banksFor_.sounds < records.size(); ++banksFor_.sounds) {
                const auto& record = records[banksFor_.sounds];
                if (record.kind == SoundKind::Post) want(record.id);
            }
            if (!records.empty()) banksFor_.lastSound = records.back();
            const auto sides = streams.SoundSides().View();
            for (; banksFor_.sides < sides.size(); ++banksFor_.sides) {
                if (const auto event = sides[banksFor_.sides].thirdPerson) want(event);
            }
            // The bank with these holds every damage type's alert too, for the watched player's hits.
            want(PawnTakeHit());
            want(PawnTakeHeadShot());
            return banksFor_.events.size() != before;
        }

        Player::BanksIn Player::LoadedBanks(const Streams& streams, const void* identity, bool loadBanks) {
            if (!loadBanks || !runAside_ || cooked_.empty() || !wwise_.loadBank || !wwise_.unloadBank) return BanksIn::All;

            const auto records = streams.Sounds().View();
            const std::uint64_t now = Platform::TickMs();
            const std::size_t read = banksFor_.sounds;
            const bool same = identity == banksFor_.identity && read <= records.size() && (!read || std::memcmp(&records[read - 1], &banksFor_.lastSound, sizeof(SoundRecord)) == 0);
            if (!same) banksFor_ = {.identity = identity};
            if (ReadBankEvents(streams)) {
                banksCheckedAt_ = now;
                WantBanks(banksFor_.events, !same);
            } else if (now - banksCheckedAt_ >= BanksCheckMs && !banksChecking_.exchange(true, std::memory_order_acquire)) {
                banksCheckedAt_ = now;
                runAside_([this] {
                    LoadMissingBanks();
                    banksChecking_.store(false, std::memory_order_release);
                });
            }

            const std::uint64_t done = banksDone_.load(std::memory_order_acquire);
            if (done == banksWanted_.load(std::memory_order_relaxed)) return BanksIn::All;
            return done >= banksOpened_ ? BanksIn::First : BanksIn::None;
        }

        void Player::WantBanks(std::vector<std::uint32_t> events, bool opens) {
            const auto wanted = banksWanted_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (opens) banksOpened_ = wanted;
            runAside_([this, wanted, opened = banksOpened_, events = std::move(events)] { LoadBanks(wanted, opened, events); });
        }

        void Player::LoadBanks(std::uint64_t wanted, std::uint64_t opened, const std::vector<std::uint32_t>& events) {
            if (wanted != banksWanted_.load(std::memory_order_relaxed)) return;

            std::vector<std::wstring> names;
            if (!events.empty()) {
                std::scoped_lock lock(indexLock_);
                if (!index_) index_ = SoundBanks::Index::Read(cooked_);
                for (const auto* bank : index_->BanksFor(events))
                    names.push_back(bank->name);
            }

            {
                std::scoped_lock lock(banksLock_);
                // More events can be covered by other banks, but sounds may still play from those a recording has.
                if (std::exchange(wantedBanksOpened_, opened) != opened) wantedBanks_.clear();
                for (auto& name : names) {
                    if (std::find(wantedBanks_.begin(), wantedBanks_.end(), name) == wantedBanks_.end()) wantedBanks_.push_back(std::move(name));
                }
            }

            unloadDue_.store(true, std::memory_order_relaxed);
            LoadMissingBanks();
            if (wwise_.prefetch) wwise_.prefetch(events.data(), events.size());
            // A later call can be through first.
            std::uint64_t done = banksDone_.load(std::memory_order_relaxed);
            while (done < wanted && !banksDone_.compare_exchange_weak(done, wanted, std::memory_order_release, std::memory_order_relaxed)) {
            }
        }

        bool Player::VoiceBankReady(std::uint32_t event, bool loadBanks) {
            if (!loadBanks || !runAside_ || cooked_.empty() || !wwise_.loadBank || !wwise_.unloadBank) return true;

            if (event != voiceBankEvent_) {
                voiceBankEvent_ = event;
                WantVoiceBanks(event);
            }

            return voiceBanksDone_.load(std::memory_order_acquire) == voiceBanksWanted_.load(std::memory_order_relaxed);
        }

        void Player::WantVoiceBanks(std::uint32_t event) {
            const auto wanted = voiceBanksWanted_.fetch_add(1, std::memory_order_relaxed) + 1;
            runAside_([this, wanted, event] { LoadVoiceBanks(wanted, event); });
        }

        void Player::LoadVoiceBanks(std::uint64_t wanted, std::uint32_t event) {
            if (wanted != voiceBanksWanted_.load(std::memory_order_relaxed)) return;

            std::vector<std::wstring> names;
            if (event) {
                std::scoped_lock lock(indexLock_);
                if (!index_) index_ = SoundBanks::Index::Read(cooked_);
                const std::array<std::uint32_t, 1> single{event};
                for (const auto* bank : index_->BanksFor(single))
                    names.push_back(bank->name);
            }

            {
                std::scoped_lock lock(banksLock_);
                voiceBanks_ = std::move(names);
            }

            unloadDue_.store(true, std::memory_order_relaxed);
            LoadMissingBanks();
            voiceBanksDone_.store(wanted, std::memory_order_release);
        }

        void Player::LoadMissingBanks() {
            if (!wwise_.isInitialized || !wwise_.isInitialized()) return;

            std::scoped_lock loadGuard(loadLock_);
            const auto contains = [](const std::vector<std::wstring>& list, const std::wstring& name) { return std::find(list.begin(), list.end(), name) != list.end(); };

            std::vector<std::wstring> missing;
            {
                std::scoped_lock lock(banksLock_);
                const auto collect = [&](const std::vector<std::wstring>& list) {
                    for (const auto& name : list) {
                        if (!contains(loadedBanks_, name) && !contains(missing, name)) missing.push_back(name);
                    }
                };
                collect(wantedBanks_);
                collect(voiceBanks_);
            }

            for (const auto& name : missing) {
                bool stillWanted = false;
                {
                    std::scoped_lock lock(banksLock_);
                    stillWanted = (contains(wantedBanks_, name) || contains(voiceBanks_, name)) && !contains(loadedBanks_, name);
                    if (stillWanted) {
                        loadingBank_ = name;
                        loadingTaken_ = false;
                    }
                }
                if (!stillWanted) continue;

                std::uint32_t bank = 0;
                const bool room = PoolWithinLimit(wwise_, MostOfPoolForBanks);
                const int result = room ? wwise_.loadBank(name.c_str(), NewPool, bank) : 0;
                {
                    // If the game requested this bank concurrently, transfer ownership to the game.
                    std::scoped_lock lock(banksLock_);
                    loadingBank_.clear();
                    if (result == WwiseApi::AkSuccess && !loadingTaken_) loadedBanks_.push_back(name);
                }
            }
        }

        void Player::UnloadUnwanted() {
            if (!unloadDue_.load(std::memory_order_relaxed)) return;
            unloadDue_.store(false, std::memory_order_relaxed);

            const bool ready = wwise_.unloadBank && wwise_.isInitialized && wwise_.isInitialized();
            // Hold banksLock_ across the UnloadBank queue call so neither the runner nor the game races it.
            std::scoped_lock lock(banksLock_);
            std::erase_if(loadedBanks_, [&](const std::wstring& loaded) {
                if (std::find(wantedBanks_.begin(), wantedBanks_.end(), loaded) != wantedBanks_.end()) return false;
                if (std::find(voiceBanks_.begin(), voiceBanks_.end(), loaded) != voiceBanks_.end()) return false;
                if (ready) wwise_.unloadBank(loaded.c_str(), nullptr, [](std::uint32_t, const void*, int, int, void*) {}, nullptr);
                return true;
            });
        }

        void Player::GameLoadsBank(const wchar_t* name) {
            if (!name) return;
#ifdef _WIN32
            const auto same = [name](const std::wstring& bank) { return _wcsicmp(bank.c_str(), name) == 0; };
#else
            const auto same = [name](const std::wstring& bank) { return std::equal(bank.begin(), bank.end(), name, name + std::wcslen(name), [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); }); };
#endif
            std::scoped_lock lock(banksLock_);
            std::erase_if(loadedBanks_, same);
            if (!loadingBank_.empty() && same(loadingBank_)) loadingTaken_ = true;
        }

        bool Player::LearnEvents(std::span<const SoundRecord> records, const void* identity, const Hearing& hearing, bool banksReady) {
            if (!runAside_ || !wwise_.queryObjects || !wwise_.positioning) return true;

            if (identity != factsIdentity_) {
                factsIdentity_ = identity;
                factsIn_ = false;
                factsAsked_.clear();
                factsOf_ = nullptr;
            }
            if (!banksReady) return factsIn_;

            if (records.data() != factsOf_ || factsRead_ > records.size()) {
                factsOf_ = records.data();
                factsRead_ = 0;
            }

            for (; factsRead_ < records.size(); ++factsRead_) {
                const auto& record = records[factsRead_];
                if (record.kind != SoundKind::Post || record.player == NoStreamPlayer || !factsAsked_.insert(record.id).second) continue;
                if (record.player == hearing.recorder)
                    factsWanted_.push_back(record.id);
                else
                    namesWanted_ = true;
            }

            if (factsWanted_.empty() && !namesWanted_) {
                if (!factsBusy_.load(std::memory_order_acquire)) factsIn_ = true;
                return factsIn_;
            }
            if (factsBusy_.exchange(true)) return factsIn_;

            namesWanted_ = false;
            runAside_([this, recorders = std::exchange(factsWanted_, {})] {
                ReadEventFacts(recorders);
                factsBusy_.store(false, std::memory_order_release);
            });
            return factsIn_;
        }

        // A "_1p" event name: its third-person twin's ID maps to it. Looping events are skipped: a first-person loop
        // would not be stopped by the third-person stop event. A local UI sound's or damage alert's ID goes to ownScreen.
        void NoteEventName(const char* name, std::unordered_map<std::uint32_t, std::uint32_t>& firstPerson, std::unordered_set<std::uint32_t>& ownScreen) {
            const auto startsWith = [name](std::string_view prefix) {
                for (std::size_t i = 0; i < prefix.size(); ++i)
                    if (std::tolower(static_cast<unsigned char>(name[i])) != prefix[i]) return false;
                return true;
            };
            if (!std::strstr(name, "_1p") && !startsWith("ui_") && !startsWith("pc_shared_damagealert_")) return;

            wchar_t wide[260]{};
            std::size_t length = 0;
            for (; name[length] && length + 1 < std::size(wide); ++length)
                wide[length] = static_cast<wchar_t>(std::tolower(static_cast<unsigned char>(name[length])));

            const auto read = SoundCapture::ReadEventName(wide);
            if (read.side & SoundOwnScreen) ownScreen.insert(read.id);
            if (!(read.side & SoundFirstPerson) || !read.thirdPerson) return;
            if (length < 5 || std::wcscmp(wide + length - 5, L"_play") != 0 || std::wcsstr(wide, L"_lp")) return;
            firstPerson[read.thirdPerson] = read.id;
        }

        void Player::ReadEventFacts(const std::vector<std::uint32_t>& recorders) {
            if (!wwise_.isInitialized || !wwise_.isInitialized()) return;

            for (const auto event : recorders) {
                std::array<ObjectInfo, 32> objects{};
                std::uint32_t count = static_cast<std::uint32_t>(objects.size());
                if (wwise_.queryObjects(event, count, objects.data()) != WwiseApi::AkSuccess) continue;

                bool targets = false;
                bool attenuated = false;
                for (std::uint32_t i = 0; i < (std::min)(count, static_cast<std::uint32_t>(objects.size())); ++i) {
                    if (objects[i].depth != 0) continue;
                    PositioningInfo info{};
                    if (wwise_.positioning(objects[i].object, info) != WwiseApi::AkSuccess) continue;
                    targets = true;
                    attenuated = attenuated || info.attenuated;
                }
                if (targets && !attenuated) factsMade_.heardAnywhere.insert(event);
            }

#ifdef _WIN32
            // UE3's name table is append-only; rescan periodically to catch newly loaded "_1p" event names.
            constexpr std::uint64_t NamesEveryMs = 30000;
            const std::uint64_t now = Platform::TickMs();
            if (!namesReadAt_ || now - namesReadAt_ >= NamesEveryMs) {
                namesReadAt_ = now;
                const int names = GameReads::NameCount();
                char name[260]{};
                for (int index = 0; index < names; ++index) {
                    if (GameReads::ReadName(index, name, sizeof(name))) NoteEventName(name, factsMade_.firstPerson, factsMade_.ownScreen);
                }
            }
#else
            // No game runs beside the browser viewer: its files name the same events, read once.
            if (!namesReadAt_) {
                namesReadAt_ = Platform::TickMs();
                for (const char* query : {"_1p", "ui_", "pc_shared_damagealert_"}) {
                    const auto reply = GameFiles::CallFromAside()("workspace.search", {{"query", query}, {"class", "AkEvent"}, {"limit", 200000}});
                    if (!reply.error.empty() || !reply.result.is_object()) continue;
                    for (const auto& hit : reply.result.value("results", nlohmann::json::array())) {
                        const std::string object = hit.value("object", std::string());
                        NoteEventName(object.substr(object.rfind('.') + 1).c_str(), factsMade_.firstPerson, factsMade_.ownScreen);
                    }
                }
            }
#endif

            auto facts = std::make_shared<const EventFacts>(factsMade_);
            std::scoped_lock lock(factsLock_);
            facts_ = std::move(facts);
        }

        void Player::LearnSourceOrder(std::span<const SoundRecord> records, const void* identity) {
            if (identity != sourceOrderOf_ || records.size() < nextOfSource_.size()) {
                sourceOrderOf_ = identity;
                nextOfSource_.clear();
                lastOfSource_.clear();
            }
            for (std::size_t index = nextOfSource_.size(); index < records.size(); ++index) {
                nextOfSource_.push_back(NoRecord);
                const std::uint16_t source = records[index].source;
                if (source == NoSoundSource) continue;
                if (const auto last = lastOfSource_.find(source); last != lastOfSource_.end()) nextOfSource_[last->second] = static_cast<std::uint32_t>(index);
                lastOfSource_[source] = static_cast<std::uint32_t>(index);
            }
        }

        // The index of the emitter's source's next record after `now`, NoRecord when it has none.
        std::uint32_t Player::NextUse(const Emitter& emitter, std::size_t now) const {
            std::uint32_t next = emitter.lastRecord < nextOfSource_.size() ? nextOfSource_[emitter.lastRecord] : NoRecord;
            while (next != NoRecord && next <= now)
                next = nextOfSource_[next];
            return next;
        }

        std::size_t Player::EmitterFor(const SoundRecord& record, std::size_t recordIndex) {
            if (record.source != NoSoundSource) {
                if (const auto known = bySource_.find(record.source); known != bySource_.end()) {
                    emitters_[known->second].lastUsed = ++uses_;
                    return known->second;
                }
            }

            // Taking an emitter stops what it plays, so one whose source the recording never uses again goes first, the
            // least recently used of those; failing that, the one used again last, as a loop's stop is still to come.
            std::size_t chosen = Emitters;
            std::uint32_t chosenNext = NoRecord;
            for (std::size_t index = 0; index < Emitters; ++index) {
                const Emitter& emitter = emitters_[index];
                if (!emitter.mapped) {
                    chosen = index;
                    break;
                }

                const std::uint32_t next = NextUse(emitter, recordIndex);
                bool better = chosen == Emitters;
                if (!better && next == NoRecord && chosenNext == NoRecord)
                    better = emitter.lastUsed < emitters_[chosen].lastUsed;
                else if (!better)
                    better = next > chosenNext;
                if (better) {
                    chosen = index;
                    chosenNext = next;
                }
            }

            if (emitters_[chosen].mapped) {
                wwise_.stopAll(EmitterObject(chosen));
                Unmap(chosen);
            }

            auto& emitter = emitters_[chosen];
            emitter.mapped = true;
            emitter.source = record.source;
            emitter.player = record.player;
            emitter.global = (record.flags & SoundGlobal) != 0;
            emitter.follows = true;
            emitter.lastUsed = ++uses_;
            emitter.lastRecord = static_cast<std::uint32_t>(recordIndex);
            if (record.source != NoSoundSource) bySource_[record.source] = chosen;
            return chosen;
        }

        void Player::PlaceObject(std::uint64_t object, Position& lastAt, bool& placed, const Position& where) {
            if (placed && Math::Distance(ToVec3(lastAt), ToVec3(where)) < 1.0f) return;
            // The sound engine is the game's and isn't known to take a place that isn't a number.
            if (!std::isfinite(where.x) || !std::isfinite(where.y) || !std::isfinite(where.z)) return;
            WwiseApi::Transform transform{};
            TransformOf(where, {1, 0, 0}, {0, 0, 1}, transform);
            wwise_.setPosition(object, transform);
            lastAt = where;
            placed = true;
        }

        void Player::Place(std::size_t index, const Position& where) {
            auto& emitter = emitters_[index];
            PlaceObject(EmitterObject(index), emitter.at, emitter.placed, where);
        }

        void Player::LearnOwnSources(const Streams& streams, std::span<const SoundRecord> records) {
            const auto sides = streams.SoundSides().View();
            const bool same = &streams == ownSourcesOf_ && ownSidesRead_ <= sides.size() && (!ownSidesRead_ || std::memcmp(&sides[ownSidesRead_ - 1], &ownLastSide_, sizeof(ownLastSide_)) == 0);
            if (!same) {
                ownSourcesOf_ = &streams;
                ownSidesRead_ = 0;
                ownSources_.clear();
            }

            for (; ownSidesRead_ < sides.size(); ++ownSidesRead_) {
                const auto& side = sides[ownSidesRead_];
                if (side.sound >= records.size()) break;
                const auto& record = records[side.sound];
                if ((side.flags & SoundOwnScreen) && record.player == NoStreamPlayer && record.source != NoSoundSource && !(record.flags & SoundGlobal)) ownSources_.insert(record.source);
                ownLastSide_ = side;
            }
        }

        std::uint32_t Player::EventFor(const Streams& streams, const SoundRecord& record, std::size_t index, const Hearing& hearing) {
            const auto* side = SideOf(streams.SoundSides().View(), index);
            std::shared_ptr<const std::vector<std::uint32_t>> everyones;
            {
                std::scoped_lock lock(everyonesLock_);
                everyones = everyones_;
            }
            if (everyones && std::binary_search(everyones->begin(), everyones->end(), record.id)) return record.id;

            std::shared_ptr<const EventFacts> facts;
            {
                std::scoped_lock lock(factsLock_);
                facts = facts_;
            }

            const bool ownEmitter = record.player == NoStreamPlayer && ownSources_.contains(record.source);
            const bool ownScreen = ownEmitter || (side && (side->flags & SoundOwnScreen)) || (facts && facts->ownScreen.contains(record.id));
            const bool recordersEyes = hearing.recorder != NoStreamPlayer && hearing.eyes == hearing.recorder;
            if (ownScreen && !recordersEyes) return 0;

            if (!side || !(side->flags & SoundFirstPerson)) {
                if (!facts || record.player == NoStreamPlayer) return record.id;
                if (record.player == hearing.recorder && !recordersEyes && facts->heardAnywhere.contains(record.id)) return 0;
                if (record.player == hearing.eyes && record.player != hearing.recorder) {
                    if (const auto own = facts->firstPerson.find(record.id); own != facts->firstPerson.end()) return own->second;
                }
                return record.id;
            }

            const auto owner = record.player == NoStreamPlayer ? hearing.recorder : record.player;
            if (owner != NoStreamPlayer && hearing.eyes == owner) return record.id;
            return side->thirdPerson;
        }

        void Player::Act(const Streams& streams, const SoundRecord& record, std::size_t recordIndex, const Hearing& hearing, double clock) {
            if (const auto known = bySource_.find(record.source); known != bySource_.end()) emitters_[known->second].lastRecord = static_cast<std::uint32_t>(recordIndex);
            switch (record.kind) {
                case SoundKind::Post: {
                    if (record.player == NoStreamPlayer ? !hearing.unattributed : record.player >= 32 || !(hearing.players & (1u << record.player))) return;
                    const auto event = EventFor(streams, record, recordIndex, hearing);
                    if (!event || !PoolHasRoom()) return;

                    const auto index = EmitterFor(record, recordIndex);
                    // Place before posting so the initial transient plays from the right location.
                    const auto* point = PlayerAt(streams, record.player, clock);
                    if (record.flags & SoundPlaced) {
                        const Position spot{record.x, record.y, record.z};
                        Place(index, spot);
                        // Posts placed far from the player belong to a projectile hit, deployable, or pet.
                        emitters_[index].follows = point && Math::Distance(ToVec3(spot), {point->x, point->y, point->z}) <= CarriedReach;
                    } else if (point) {
                        Place(index, {point->x, point->y, point->z});
                        emitters_[index].follows = true;
                    }
                    Tune(streams, index, clock);

                    const auto playing = wwise_.postEvent(event, EmitterObject(index), 0, nullptr, nullptr, 0, nullptr, 0);
                    if (!playing) return;

                    constexpr std::size_t MostRemembered = 4096;
                    if (playing_.size() >= MostRemembered) playing_.clear();
                    playing_[record.value] = playing;
                    return;
                }
                case SoundKind::Switch:
                    if (record.source == NoSoundSource) return;
                    wwise_.setSwitch(record.id, record.value, EmitterObject(EmitterFor(record, recordIndex)));
                    return;
                case SoundKind::End:
                    if (const auto known = bySource_.find(record.source); known != bySource_.end()) {
                        const auto index = known->second;
                        wwise_.stopAll(EmitterObject(index));
                        Unmap(index);
                    }
                    return;
                case SoundKind::StopPlaying:
                    if (const auto ours = playing_.find(record.id); ours != playing_.end()) {
                        wwise_.stopPlaying(ours->second, 0, LinearCurve);
                        playing_.erase(ours);
                    }
                    return;
            }
        }

        void Player::Follow(const Streams& streams, const Listener& listener, double clock) {
            for (std::size_t index = 0; index < Emitters; ++index) {
                const auto& emitter = emitters_[index];
                if (!emitter.mapped) continue;
                if (emitter.global) {
                    Place(index, listener.eye);
                    continue;
                }
                if (!emitter.follows) continue;
                if (eyes_ != NoStreamPlayer && emitter.player == eyes_) {
                    Place(index, listener.eye);
                    continue;
                }
                if (const auto* point = PlayerAt(streams, emitter.player, clock)) Place(index, {point->x, point->y, point->z});
            }
        }

        void Player::Play(const Streams& streams, const void* identity, double clock, bool running, const Listener& listener, const Hearing& hearing, float volume, bool loadBanks) {
            if (!Ready()) return;

            if (!std::exchange(everyonesAsked_, true) && runAside_ && !cooked_.empty()) {
                runAside_([this] {
                    auto events = std::make_shared<const std::vector<std::uint32_t>>(SoundBanks::EveryonesEvents(cooked_));
                    std::scoped_lock lock(everyonesLock_);
                    everyones_ = std::move(events);
                });
            }

            volume = std::round(std::clamp(volume, 0.0f, 1.0f) * VolumeSteps) / VolumeSteps;
            const auto records = streams.Sounds().View();

            // Switching perspective resets active sounds so perspective-specific loops do not linger.
            if (hearing.eyes != eyes_ || hearing.recorder != recorder_) {
                eyes_ = hearing.eyes;
                recorder_ = hearing.recorder;
                Silence();
                schedule_ = {};
                damageTaken_ = 0.0f;
                healthBurst_ = 100.0f;
                damageTakenUntil_ = 0.0f;
            }

            const BanksIn banks = LoadedBanks(streams, identity, loadBanks);
            const bool factsReady = LearnEvents(records, identity, hearing, banks == BanksIn::All);
            const auto step = schedule_.Advance(records, identity, clock, running && volume > 0 && banks != BanksIn::None && factsReady);
            if (step.stopAll) Silence();
            if (!schedule_.Running()) return;
            LearnTakeHits(streams.Combat().View());

            if (!Register()) {
                schedule_ = {};
                return;
            }

            if (volume != volume_) {
                volume_ = volume;
                for (std::size_t index = 0; index < Objects; ++index)
                    wwise_.setVolume(EmitterObject(index), volume);
            }

            WwiseApi::Transform at{};
            TransformOf(listener.eye, listener.forward, listener.up, at);
            if (!listenerPlaced_ || std::memcmp(at, listenerAt_, sizeof(at)) != 0) {
                std::memcpy(listenerAt_, at, sizeof(at));
                listenerPlaced_ = true;
                wwise_.setListenerPosition(listenerAt_, ListenerIndex);
            }

            LearnOwnSources(streams, records);
            LearnSourceOrder(records, identity);
            if (step.restoreSwitches) {
                for (const auto& record : Window(records, static_cast<float>(clock - SwitchesLookBack), static_cast<float>(clock))) {
                    if (record.kind == SoundKind::Switch) Act(streams, record, static_cast<std::size_t>(&record - records.data()), hearing, clock);
                }
            }
            // Ahead of the recorded posts, so the recording player's own alerts take the damage they came with.
            if (step.to > step.from) HitSounds(streams, hearing, step.from, step.to);
            // TgPawn.DamageTakenRTPCReset.
            if (damageTakenUntil_ > 0.0f && clock >= damageTakenUntil_) {
                damageTaken_ = 0.0f;
                healthBurst_ = 100.0f;
                damageTakenUntil_ = 0.0f;
            }
            for (std::size_t i = step.first; i < step.last; ++i)
                Act(streams, records[i], i, hearing, clock);

            for (std::size_t index = 0; index <= Emitters; ++index) {
                if (index == Emitters || emitters_[index].mapped) Tune(streams, index, clock);
            }
            Follow(streams, listener, clock);
            PlaceObject(ScreenObject(), screenAt_, screenPlaced_, listener.eye);
        }

        void Player::PrepareVoiceBank(std::uint32_t event, bool loadBanks) {
            if (!event || !Ready()) return;
            VoiceBankReady(event, loadBanks);
        }

        bool Player::PlayVoice(std::uint64_t token, std::uint32_t event, float volume, bool loadBanks) {
            if (!token || !Ready()) return false;

            volume = std::round(std::clamp(volume, 0.0f, 1.0f) * VolumeSteps) / VolumeSteps;
            if (volume <= 0.0f) return false;

            if (!event) {
                if (token != voiceToken_) {
                    if (registered_ && voicePosted_) wwise_.stopAll(VoiceObject());
                    voiceToken_ = token;
                    voicePosted_ = false;
                }
                return false;
            }

            if (!VoiceBankReady(event, loadBanks)) return false;
            if (!Register()) return false;

            if (volume != volume_) {
                volume_ = volume;
                for (std::size_t index = 0; index < Objects; ++index)
                    wwise_.setVolume(EmitterObject(index), volume);
            }

            if (token != voiceToken_) {
                if (voicePosted_) wwise_.stopAll(VoiceObject());
                voiceToken_ = token;
                voicePosted_ = PoolHasRoom() && wwise_.postEvent(event, VoiceObject(), 0, nullptr, nullptr, 0, nullptr, 0) != 0;
            }

            return voicePosted_;
        }

        void Player::StopVoice(std::uint64_t token) {
            if (token && token != voiceToken_) return;
            if (registered_ && voicePosted_ && Ready()) wwise_.stopAll(VoiceObject());
            voiceToken_ = 0;
            voicePosted_ = false;
            if (voiceBankEvent_) {
                voiceBankEvent_ = 0;
                WantVoiceBanks(0);
            }
        }

        void Player::SetScreenSounds(const SoundBanks::ScreenSounds& sounds) {
            auto shared = std::make_shared<const SoundBanks::ScreenSounds>(sounds);
            std::scoped_lock lock(everyonesLock_);
            screenSounds_ = std::move(shared);
        }

        // TgPawn.PlayTakeHit: the hit player's own sounds take the largest damage of the moment as "DamageTaken", held
        // for m_fDamageTakenRTPCSustainDuration after it last rose, and the health left as "PlayerHealthPercentBurst".
        void Player::FeelDamage(float at, float amount, std::optional<float> health) {
            constexpr float Sustain = 0.75f, MostDamage = 100000.0f;
            amount = (std::min)(amount, MostDamage);
            if (at >= damageTakenUntil_ || at < damageTakenUntil_ - Sustain) damageTaken_ = 0.0f;
            if (health) healthBurst_ = *health;
            if (amount <= damageTaken_) return;
            damageTaken_ = amount;
            damageTakenUntil_ = at + Sustain;
        }

        // TgPawn.SetAkPlayerHealthPercent sets "PlayerHealthPercent" on each pawn and, for the viewed one, on the
        // player's own sounds; the hit parameters are only ever set on the player's own sounds.
        void Player::Tune(const Streams& streams, std::size_t index, double clock) {
            if (!wwise_.setParameter) return;

            const bool screen = index == Emitters;
            const std::uint8_t player = screen ? eyes_ : emitters_[index].player;
            const bool recordersEyes = recorder_ != NoStreamPlayer && eyes_ == recorder_;
            const bool own = screen || (player != NoStreamPlayer && player == eyes_) || (player == NoStreamPlayer && recordersEyes);
            const auto health = HealthPercentAt(streams, player == NoStreamPlayer && own ? eyes_ : player, clock);

            auto& tuned = tuned_[index];
            const auto set = [&](std::uint32_t parameter, float& sent, float value) {
                if (std::abs(sent - value) < 0.5f) return;
                sent = value;
                wwise_.setParameter(parameter, value, EmitterObject(index), 0, LinearCurve, false);
            };
            static const std::uint32_t HealthPercent = SoundCapture::NameId(L"PlayerHealthPercent");
            static const std::uint32_t HealthBurst = SoundCapture::NameId(L"PlayerHealthPercentBurst");
            static const std::uint32_t DamageTaken = SoundCapture::NameId(L"DamageTaken");
            // Init bank's default, where the game never sets it.
            constexpr float UnsetBurst = 50.0f;
            if (health) set(HealthPercent, tuned.health, *health);
            set(HealthBurst, tuned.burst, own ? healthBurst_ : UnsetBurst);
            if (own) set(DamageTaken, tuned.damageTaken, damageTaken_);
        }

        void Player::HitSounds(const Streams& streams, const Hearing& hearing, double from, double to) {
            const auto eyes = hearing.eyes;
            if (eyes == NoStreamPlayer || eyes >= 32 || !(hearing.players & (1u << eyes))) return;
            // What the recording player heard of these is in the recording.
            const bool recorded = eyes == hearing.recorder;

            if (!PoolHasRoom()) return;

            std::shared_ptr<const SoundBanks::ScreenSounds> screen;
            std::shared_ptr<const std::map<int, SoundBanks::TakeHitSounds>> takeHits;
            {
                std::scoped_lock lock(everyonesLock_);
                screen = screenSounds_;
                takeHits = takeHits_;
            }

            const auto post = [&](std::uint32_t event) {
                if (event) wwise_.postEvent(event, ScreenObject(), 0, nullptr, nullptr, 0, nullptr, 0);
            };

            constexpr std::uint8_t Headshot = 2;
            constexpr std::uint8_t Latent = 16;
            const auto takeHitOf = [&](const CombatRecord& hit) {
                SoundBanks::TakeHitSounds sounds;
                if (takeHits)
                    if (const auto known = takeHits->find(hit.device); known != takeHits->end() && !SummonOf(hit)) sounds = known->second;
                if (hit.flags & Headshot) return sounds.headshot ? sounds.headshot : PawnTakeHeadShot();
                return sounds.hit ? sounds.hit : PawnTakeHit();
            };

            const auto combat = streams.Combat().View();
            float markedAt = -1.0f;
            float hurtAt = -1.0f;
            const std::size_t end = IndexAfter(combat, to);
            for (std::size_t i = (std::max)(IndexAfter(combat, from), end - (std::min)(end, SoundSchedule::MostInStep)); i < end; ++i) {
                const auto& hit = combat[i];
                if (hit.code != static_cast<std::uint8_t>(EventCode::Hit)) continue;
                // Pellets of one shot share a moment and sound once.
                if (!recorded && screen && hit.source == eyes && !SummonOf(hit) && hit.at != markedAt) {
                    markedAt = hit.at;
                    post((hit.flags & Headshot) ? screen->headshot : hit.target == NoStreamPlayer ? screen->shield : (hit.flags & Latent) ? screen->damageOverTime : screen->hit);
                }
                // The watched player's own getting-hit sound, which damage over time does not make.
                if (hit.target == eyes && hit.amount > 0 && !(hit.flags & Latent)) {
                    FeelDamage(hit.at, hit.amount, HealthPercentAt(streams, eyes, hit.at));
                    if (!recorded && hit.at != hurtAt) {
                        Tune(streams, Emitters, hit.at);
                        post(takeHitOf(hit));
                    }
                    hurtAt = hit.at;
                }
            }

            const auto kills = streams.Kills().View();
            for (std::size_t i = IndexAfter(kills, from), end = IndexAfter(kills, to); !recorded && screen && i < end; ++i) {
                if (kills[i].killer == eyes) post(screen->kill);
            }
        }

        void Player::LearnTakeHits(std::span<const CombatRecord> combat) {
            if (combat.data() != takeHitsOf_ || takeHitsRead_ > combat.size()) {
                takeHitsOf_ = combat.data();
                takeHitsRead_ = 0;
            }

            // More weapons than a match has. Each one asked about is a search of the game's files.
            constexpr std::size_t MostDevices = 512;
            std::vector<int> devices;
            for (; takeHitsRead_ < combat.size(); ++takeHitsRead_) {
                const auto& hit = combat[takeHitsRead_];
                if (takeHitsAsked_.size() >= MostDevices) continue;
                if (hit.code == static_cast<std::uint8_t>(EventCode::Hit) && hit.device > 0 && !SummonOf(hit) && takeHitsAsked_.insert(hit.device).second) devices.push_back(hit.device);
            }
            if (devices.empty()) return;

            readFiles_([this, devices = std::move(devices)](const GameFiles::Call& call) {
                const auto read = SoundBanks::ReadTakeHitSounds(call, devices);
                std::scoped_lock lock(everyonesLock_);
                auto merged = takeHits_ ? std::make_shared<std::map<int, SoundBanks::TakeHitSounds>>(*takeHits_) : std::make_shared<std::map<int, SoundBanks::TakeHitSounds>>();
                merged->insert(read.begin(), read.end());
                takeHits_ = std::move(merged);
            });
        }

        // --- Bank hooks and player singleton ---

        std::atomic<float> userVolume{DefaultVolume};
        std::uint64_t lastPlay = 0;
        bool playbackActive = false;
        std::atomic<Player*> madePlayer{nullptr};

#ifdef _WIN32
        using LoadBankFn = int (*)(const wchar_t*, int, std::uint32_t&);
        using LoadBankLaterFn = int (*)(const wchar_t*, Wwise::BankCallback, void*, int, std::uint32_t&);
        LoadBankFn gameLoadBank = nullptr;
        LoadBankLaterFn gameLoadBankLater = nullptr;

        int LoadBankHook(const wchar_t* name, int pool, std::uint32_t& bank) {
            if (Player* const player = madePlayer.load(std::memory_order_acquire)) player->GameLoadsBank(name);
            return gameLoadBank(name, pool, bank);
        }

        int LoadBankLaterHook(const wchar_t* name, Wwise::BankCallback done, void* cookie, int pool, std::uint32_t& bank) {
            if (Player* const player = madePlayer.load(std::memory_order_acquire)) player->GameLoadsBank(name);
            return gameLoadBankLater(name, done, cookie, pool, bank);
        }

        // Detours the game's LoadBank overloads so Player can detect when the game claims a bank;
        // Player itself calls through the trampolines. Disables bank loading if hooking fails.
        Wwise HookedWwise() {
            Wwise wwise = GameWwise();
            gameLoadBank = wwise.loadBank;
            gameLoadBankLater = WwiseApi::FindExport<LoadBankLaterFn>(WwiseApi::GameModule(), "?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_WP6AXKPEBXW43@JPEAX@Z3JAEAK@Z");

            bool hooked = false;
            if (gameLoadBank && gameLoadBankLater) {
                DetourTransaction transaction("match ledger sound banks", DetourTransaction::Threads::All);
                transaction.Attach(&gameLoadBank, &LoadBankHook, "LoadBank");
                transaction.Attach(&gameLoadBankLater, &LoadBankLaterHook, "LoadBank, not waited for");
                hooked = transaction.Commit();
            }

            wwise.loadBank = hooked ? gameLoadBank : nullptr;
            return wwise;
        }
#else
        // No game loads banks beside the browser's engine.
        Wwise HookedWwise() {
            return GameWwise();
        }
#endif

        Player& Instance() {
            static Player* const player = [] {
                static Player made(HookedWwise(), GameFiles::RunAside, [](GameFiles::Job job) { GameFiles::Run(std::move(job), GameFiles::Priority::Idle); }, Runtime::CookedFolder());
                madePlayer.store(&made, std::memory_order_release);
                return &made;
            }();
            return *player;
        }

#ifdef _WIN32
        // Avoid holding extra banks from draft through match load so the match's own banks and emitters fit in Wwise's pool.
        std::uint64_t draftSeenAt = 0;

        bool BanksMayLoad() {
            if (GameContext::isInGame.load(std::memory_order_acquire)) {
                draftSeenAt = 0;
                return true;
            }

            const std::uint64_t now = Platform::TickMs();
            if (GameContext::isInDraft.load(std::memory_order_acquire)) draftSeenAt = now;
            constexpr std::uint64_t DraftToMatchMs = 120000;
            return !draftSeenAt || now - draftSeenAt > DraftToMatchMs;
        }
#else
        bool BanksMayLoad() {
            return true;
        }
#endif

#ifdef _WIN32
        // --- Listener-0 ducking (GameLevel) ---

        // Ducks the game's listener 0 via Wwise listener spatialization offsets while a replay plays.
        class GameLevel {
        public:
            explicit GameLevel(Wwise wwise) : wwise_(wwise) {}

            void Ask(float level, std::uint64_t nowMs) {
                askedAt_ = nowMs;
                keptAt_ = nowMs;
                Apply(std::clamp(std::isfinite(level) ? level : 1.0f, 0.0f, 1.0f));
            }

            void Keep(std::uint64_t nowMs) {
                const std::uint64_t since = nowMs - keptAt_;
                keptAt_ = nowMs;
                if (applied_ >= 1.0f || nowMs - askedAt_ <= GoneMs) return;
                Apply((std::min)(1.0f, applied_ + static_cast<float>(since) / RestoreMs));
            }

            void Abandon(std::uint64_t nowMs) {
                if (applied_ < 1.0f && nowMs - askedAt_ >= AbandonedMs) Apply(1.0f);
            }

            float Applied() const {
                return applied_;
            }

            static constexpr std::uint64_t GoneMs = 150;
            static constexpr std::uint64_t RestoreMs = 500;
            static constexpr std::uint64_t AbandonedMs = 1000;
            static constexpr float MutedDb = -96.0f;

        private:
            void Apply(float level) {
                const auto& w = wwise_;
                if (!w.setListenerSpatialization || !w.isInitialized || !w.isInitialized()) return;

                if (level >= 1.0f) {
                    if (applied_ < 1.0f) w.setListenerSpatialization(GameListener, true, StereoChannels, nullptr);
                    applied_ = 1.0f;
                    appliedDb_ = 0.0f;
                    return;
                }

                const float db = level > 0.0f ? (std::max)(MutedDb, 20.0f * std::log10(level)) : MutedDb;
                constexpr float SmallestStepDb = 0.1f;
                if (applied_ < 1.0f && std::abs(db - appliedDb_) < SmallestStepDb) return;

                float offsets[4] = {db, db, db, db};
                w.setListenerSpatialization(GameListener, true, StereoChannels, offsets);
                applied_ = level;
                appliedDb_ = db;
            }

            Wwise wwise_;
            float applied_ = 1.0f;
            float appliedDb_ = 0.0f;
            std::uint64_t askedAt_ = 0;
            std::uint64_t keptAt_ = 0;
        };

        std::mutex gameLevelLock;
        std::atomic<bool> gameLevelTouched{false};
        std::atomic<bool> gameLevelLowered{false};

        GameLevel& GameLevelInstance() {
            static GameLevel level(GameWwise());
            return level;
        }

        // --- XAudio2 output-rate detour ---

        HMODULE ModuleOf(const void* address) {
            HMODULE module = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module);
            return module;
        }

        // Reads Wwise's CAkSinkXAudio2 output voice via the RIP-relative sink pointer in AK::GetWwiseXAudio2Interface
        // (engine at +0x50, source voice at +0x68). Re-queried on rate changes because device switches recreate the sink.
        IXAudio2SourceVoice* WwiseOutputVoice() {
            constexpr std::size_t EngineAt = 0x50;
            constexpr std::size_t VoiceAt = 0x68;
            using EngineFn = IUnknown* (*)();
            static const auto engineOf = WwiseApi::FindExport<EngineFn>(WwiseApi::GameModule(), "?GetWwiseXAudio2Interface@AK@@YAPEAUIUnknown@@XZ");
            if (!engineOf) return nullptr;

            const auto* code = reinterpret_cast<const std::uint8_t*>(engineOf);
            if (code[0] != 0x48 || code[1] != 0x8B || code[2] != 0x0D) return nullptr;

            std::int32_t offset = 0;
            std::memcpy(&offset, code + 3, sizeof(offset));
            const auto* sink = *reinterpret_cast<const std::uint8_t* const*>(code + 7 + offset);
            IUnknown* const engine = engineOf();
            if (!sink || !engine || *reinterpret_cast<IUnknown* const*>(sink + EngineAt) != engine) return nullptr;

            auto* const voice = *reinterpret_cast<IXAudio2SourceVoice* const*>(sink + VoiceAt);
            if (!voice) return nullptr;

            const HMODULE engineModule = ModuleOf(*reinterpret_cast<void* const*>(engine));
            return engineModule && ModuleOf(*reinterpret_cast<void* const*>(voice)) == engineModule ? voice : nullptr;
        }

        // Above 1x (Wwise's voice max frequency ratio is 1.0), decimate each submitted mix buffer by `faster`
        // into a 16-slot ring (2x Wwise's 8-buffer queue) so XAudio2 drains buffers sooner.
        constexpr std::size_t SubmitSlot = 21;
        constexpr std::size_t ShortenedSlots = 16;
        using SubmitFn = HRESULT(STDMETHODCALLTYPE*)(IXAudio2SourceVoice*, const XAUDIO2_BUFFER*, const XAUDIO2_BUFFER_WMA*);

        SubmitFn voiceSubmit = nullptr;
        std::atomic<IXAudio2SourceVoice*> shortenedVoice{nullptr};
        std::atomic<std::uint32_t> shortenedChannels{0};
        std::atomic<std::uint32_t> faster{1};
        std::array<std::vector<float>, ShortenedSlots> shortenedMixes{}; // Wwise audio thread only.
        std::size_t nextShortened = 0;

        HRESULT STDMETHODCALLTYPE ShortenedSubmit(IXAudio2SourceVoice* voice, const XAUDIO2_BUFFER* buffer, const XAUDIO2_BUFFER_WMA* wma) {
            const std::uint32_t by = faster.load(std::memory_order_acquire);
            if (by <= 1 || voice != shortenedVoice.load(std::memory_order_relaxed) || !buffer || wma || buffer->PlayBegin || buffer->PlayLength || buffer->LoopCount) return voiceSubmit(voice, buffer, wma);

            const std::uint32_t channels = shortenedChannels.load(std::memory_order_relaxed);
            const std::size_t frameBytes = channels * sizeof(float);
            if (!channels || buffer->AudioBytes % frameBytes != 0) return voiceSubmit(voice, buffer, wma);

            const std::size_t frames = buffer->AudioBytes / frameBytes;
            const std::size_t kept = (std::max<std::size_t>)(1, frames / by);
            const auto* in = reinterpret_cast<const float*>(buffer->pAudioData);

            auto& out = shortenedMixes[nextShortened];
            nextShortened = (nextShortened + 1) % ShortenedSlots;
            out.assign(kept * channels, 0.0f);

            for (std::size_t frame = 0; frame < kept; ++frame) {
                const std::size_t first = frame * by;
                const std::size_t last = (std::min)(frames, first + by);
                const float share = 1.0f / static_cast<float>(last - first);
                for (std::size_t from = first; from < last; ++from) {
                    for (std::uint32_t channel = 0; channel < channels; ++channel)
                        out[frame * channels + channel] += in[from * channels + channel] * share;
                }
            }

            XAUDIO2_BUFFER shortened = *buffer;
            shortened.pAudioData = reinterpret_cast<const BYTE*>(out.data());
            shortened.AudioBytes = static_cast<UINT32>(out.size() * sizeof(float));
            return voiceSubmit(voice, &shortened, nullptr);
        }

        bool ShortenMixes(IXAudio2SourceVoice* voice) {
            static bool tried = false;
            static bool hooked = false;
            if (std::exchange(tried, true)) return hooked;

            voiceSubmit = reinterpret_cast<SubmitFn>((*reinterpret_cast<void* const* const*>(voice))[SubmitSlot]);
            DetourTransaction transaction("match ledger faster sound", DetourTransaction::Threads::All);
            transaction.Attach(&voiceSubmit, &ShortenedSubmit, "SubmitSourceBuffer");
            hooked = transaction.Commit();
            return hooked;
        }

        std::mutex outputRateLock;
        std::atomic<bool> outputRateChanged{false};
        float outputRateApplied = 1.0f;
        std::uint64_t outputRateAskedAt = 0;

        void ApplyOutputRate(float rate) {
            if (rate == outputRateApplied) return;

            IXAudio2SourceVoice* const voice = WwiseOutputVoice();
            std::uint32_t by = 1;
            if (voice) {
                voice->SetFrequencyRatio((std::min)(rate, 1.0f));
                by = static_cast<std::uint32_t>(std::lround((std::max)(rate, 1.0f)));
                if (by > 1 && ShortenMixes(voice)) {
                    XAUDIO2_VOICE_DETAILS details{};
                    voice->GetVoiceDetails(&details);
                    shortenedChannels.store(details.InputChannels, std::memory_order_relaxed);
                    shortenedVoice.store(voice, std::memory_order_relaxed);
                } else {
                    by = 1;
                }
            }

            faster.store(by, std::memory_order_release);
            outputRateApplied = rate;
            outputRateChanged.store(rate != 1.0f, std::memory_order_relaxed);
        }

        void KeepOutputRate(std::uint64_t unaskedMs) {
            if (!outputRateChanged.load(std::memory_order_relaxed)) return;
            std::lock_guard lock(outputRateLock);
            if (Platform::TickMs() - outputRateAskedAt > unaskedMs) ApplyOutputRate(1.0f);
        }

#endif

        // --- Top Play voice event cache ---

        struct VoiceKey {
            int profile = 0;
            int skin = 0;
            int voicePref = 0;

            auto operator<=>(const VoiceKey&) const = default;
        };

        std::mutex voiceCacheLock;
        std::map<VoiceKey, std::optional<std::uint32_t>> topPlayVoices;

        std::optional<std::uint32_t> LookupTopPlayVoice(int profile, int skin, int voicePref) {
            if (profile <= 0 && skin <= 0) return std::uint32_t{0};

            const VoiceKey key{profile, skin, voicePref};
            {
                std::scoped_lock lock(voiceCacheLock);
                const auto [it, added] = topPlayVoices.try_emplace(key);
                if (!added) return it->second;
            }

            GameFiles::Run([key](const GameFiles::Call& call) {
                const std::uint32_t event = SoundBanks::ReadTopPlayVoiceEvent(call, key.profile, key.skin, key.voicePref);
                std::scoped_lock lock(voiceCacheLock);
                topPlayVoices[key] = event;
            });
            return std::nullopt;
        }

#ifdef _WIN32
        // The game's mix is made for a listener who turns it down. What still comes too loud bends instead of being cut.
        std::int16_t ToPcm(float sample) {
            constexpr float Level = 0.4f;
            constexpr float Straight = 0.7f;
            constexpr float Rest = 1.0f - Straight;
            float loud = std::abs(sample) * Level;
            if (loud > Straight) loud = Straight + Rest * std::tanh((loud - Straight) / Rest);
            return static_cast<std::int16_t>(std::lround(std::copysign(loud, sample) * INT16_MAX));
        }
#endif

    } // namespace

    // --- Public entry points ---

    void Play(const Streams& streams, const void* identity, double clock, bool running, const Listener& listener, const Hearing& hearing, bool loadBanks, float gain) {
        lastPlay = Platform::TickMs();
        playbackActive = true;

        static std::atomic<bool> screenAsked{false};
        if (!screenAsked.exchange(true)) {
            GameFiles::Run([](const GameFiles::Call& call) { Instance().SetScreenSounds(SoundBanks::ReadScreenSounds(call)); }, GameFiles::Priority::Idle);
        }

        Instance().Play(streams, identity, clock, running, listener, hearing, userVolume.load(std::memory_order_relaxed) * gain, loadBanks && BanksMayLoad());
    }

    void PrepareVoice(int profile, int skin, int voicePref, bool loadBanks) {
        if (userVolume.load(std::memory_order_relaxed) <= 0.0f) return;
        const auto event = LookupTopPlayVoice(profile, skin, voicePref);
        if (event && *event) Instance().PrepareVoiceBank(*event, loadBanks && BanksMayLoad());
    }

    bool PlayVoice(std::uint64_t token, int profile, int skin, int voicePref, bool loadBanks, float gain) {
        const float volume = userVolume.load(std::memory_order_relaxed) * gain;
        if (!token || volume <= 0.0f) return false;

        lastPlay = Platform::TickMs();
        playbackActive = true;
        SetOutputRate(1.0f);

        const auto event = LookupTopPlayVoice(profile, skin, voicePref);
        if (!event) return false;

        return Instance().PlayVoice(token, *event, volume, loadBanks && BanksMayLoad());
    }

    void StopVoice(std::uint64_t token) {
        if (Player* const player = madePlayer.load(std::memory_order_acquire)) player->StopVoice(token);
    }

#ifdef _WIN32
    void SetGameLevel(float level) {
        if (level >= 1.0f && !gameLevelTouched.load(std::memory_order_relaxed)) return;
        std::lock_guard lock(gameLevelLock);
        gameLevelTouched.store(true, std::memory_order_relaxed);
        GameLevelInstance().Ask(level, Platform::TickMs());
        gameLevelLowered.store(GameLevelInstance().Applied() < 1.0f, std::memory_order_relaxed);
    }

    void SetOutputRate(float rate) {
        constexpr float Slowest = 0.1f;
        constexpr float Fastest = 4.0f;
        rate = std::isfinite(rate) ? std::clamp(rate, Slowest, Fastest) : 1.0f;
        if (rate == 1.0f && !outputRateChanged.load(std::memory_order_relaxed)) return;

        std::lock_guard lock(outputRateLock);
        outputRateAskedAt = Platform::TickMs();
        ApplyOutputRate(rate);
    }

    void OnGameTick() {
        if (Player* const player = madePlayer.load(std::memory_order_acquire)) player->UnloadUnwanted();
        KeepOutputRate(GameLevel::AbandonedMs);
        if (!gameLevelLowered.load(std::memory_order_relaxed)) return;

        std::lock_guard lock(gameLevelLock);
        GameLevelInstance().Abandon(Platform::TickMs());
        gameLevelLowered.store(GameLevelInstance().Applied() < 1.0f, std::memory_order_relaxed);
    }
#else
    // The browser has no game sound to duck under a replay.
    void SetGameLevel(float) {}

    void SetOutputRate(float rate) {
        constexpr float Slowest = 0.1f;
        constexpr float Fastest = 4.0f;
        SoundEngine::SetOutputRate(std::isfinite(rate) ? std::clamp(rate, Slowest, Fastest) : 1.0f);
    }

    void OnGameTick() {}
#endif

    void OnPresent() {
#ifdef _WIN32
        KeepOutputRate(GameLevel::GoneMs);
        if (gameLevelLowered.load(std::memory_order_relaxed)) {
            std::lock_guard lock(gameLevelLock);
            GameLevelInstance().Keep(Platform::TickMs());
            gameLevelLowered.store(GameLevelInstance().Applied() < 1.0f, std::memory_order_relaxed);
        }
#else
        // The game tick that unloads banks in game; the browser's engine runs on this thread.
        if (Player* const player = madePlayer.load(std::memory_order_acquire)) player->UnloadUnwanted();
        SoundEngine::Pump();
#endif

        // Poll every frame so a draft is noticed even when no view is open.
        const bool banksMayLoad = BanksMayLoad();
        constexpr std::uint64_t GoneMs = 250;
        constexpr std::uint64_t ReleaseMs = 10000;
        if (!lastPlay) return;

        if (!banksMayLoad) Instance().DropBanks();

        const std::uint64_t idle = Platform::TickMs() - lastPlay;
        if (playbackActive && idle > GoneMs) {
            Instance().Stop();
            playbackActive = false;
        }
        if (idle > ReleaseMs) {
            Instance().Release();
            lastPlay = 0;
        }
    }

#ifdef _WIN32
    struct Rendering::State {
        // The engine is one for the whole module.
        static inline std::mutex engineTaken;

        std::unique_lock<std::mutex> engine{engineTaken};
        const Streams& streams;
        double clock;
        std::int64_t mixed = 0;
        Player player{SoundEngine::Engine(), [](const std::function<void()>& work) { work(); }, [](const GameFiles::Job& job) { job(GameFiles::CallFromAside()); }, Runtime::CookedFolder()};

        State(const Streams& played, double from) : streams(played), clock(from) {}

        ~State() {
            SoundEngine::Reset();
        }

        void Play(const Listener& listener, const Hearing& hearing) {
            player.Play(streams, this, clock + static_cast<double>(mixed) / SampleRate, true, listener, hearing, 1.0f, true);
        }
    };

    static_assert(Rendering::SampleRate == SoundMixer::SampleRate);

    Rendering::Rendering(const Streams& streams, std::uint8_t recorder, double from, const Opening& opening) : opening_(std::llround(opening.seconds * SampleRate)) {
        if (opening_ > 0) MixVoice(streams, opening);
        // What plays on from just before the start is heard from the start.
        constexpr double LeadIn = 5.0;
        leadIn_ = std::llround((std::min)(from, LeadIn) * SampleRate);
        state_ = std::make_unique<State>(streams, from - static_cast<double>(leadIn_) / SampleRate);
        state_->player.SetScreenSounds(SoundBanks::ReadScreenSounds(GameFiles::CallFromAside()));
        // The first call reads the banks and the events' facts, the second finds them read.
        for (int call = 0; call < 2; ++call)
            state_->Play({}, {.recorder = recorder});
    }

    Rendering::~Rendering() = default;

    // By itself and ahead, since the match's sounds are mixed from before the opening's end.
    void Rendering::MixVoice(const Streams& streams, const Opening& opening) {
        constexpr double LongestLine = 10.0;
        constexpr std::size_t Step = SampleRate / 120;
        State state(streams, 0);
        const std::uint32_t event = SoundBanks::ReadTopPlayVoiceEvent(GameFiles::CallFromAside(), opening.profile, opening.skin, opening.voicePref);
        if (!state.player.PlayVoice(1, event, 1.0f, true)) return;

        voice_.resize(static_cast<std::size_t>((opening.voiceAt + LongestLine) * SampleRate) * 2);
        std::array<float, Step> left{};
        std::array<float, Step> right{};
        for (auto at = static_cast<std::size_t>(opening.voiceAt * SampleRate); (at + Step) * 2 <= voice_.size(); at += Step) {
            SoundEngine::Pump();
            SoundMixer::Render(left.data(), right.data(), static_cast<int>(Step));
            for (std::size_t i = 0; i < Step; ++i) {
                voice_[(at + i) * 2] = left[i];
                voice_[(at + i) * 2 + 1] = right[i];
            }
        }
    }

    void Rendering::Next(const Listener& listener, const Hearing& hearing, std::span<std::int16_t> samples) {
        constexpr int Step = SampleRate / 120;
        std::array<float, Step> left{};
        std::array<float, Step> right{};
        const auto mix = [&](int count) {
            state_->Play(listener, hearing);
            SoundEngine::Pump();
            SoundMixer::Render(left.data(), right.data(), count);
            state_->mixed += count;
        };
        const auto withVoice = [this](float sample, std::size_t at) { return ToPcm(at < voice_.size() ? sample + voice_[at] : sample); };

        for (std::size_t done = 0; done < samples.size() / 2;) {
            int count = static_cast<int>((std::min)(samples.size() / 2 - done, std::size_t{Step}));
            if (given_ < opening_) {
                count = static_cast<int>((std::min)(opening_ - given_, std::int64_t{count}));
            } else {
                for (; leadIn_ > 0; leadIn_ -= Step)
                    mix(static_cast<int>((std::min)(leadIn_, std::int64_t{Step})));
                mix(count);
            }

            for (int i = 0; i < count; ++i, ++done, ++given_) {
                const auto at = static_cast<std::size_t>(given_) * 2;
                samples[done * 2] = withVoice(left[i], at);
                samples[done * 2 + 1] = withVoice(right[i], at + 1);
            }
        }
    }
#endif

    float Volume() {
        return userVolume.load(std::memory_order_relaxed);
    }

    void SetVolume(float value) {
        userVolume.store(std::clamp(std::isfinite(value) ? value : 0.0f, 0.0f, 1.0f), std::memory_order_relaxed);
    }

} // namespace MatchLedger::SoundPlayer
