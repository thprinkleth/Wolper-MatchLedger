#include "Storage/MatchLedgerArchive.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerGameFiles.h"
#include "Storage/MatchLedgerStorage.h"
#include "Storage/MatchLedgerStreamFile.h"
#include "Support/MatchLedgerAtomicShared.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::Archive {
    namespace {
        namespace fs = std::filesystem;

        // Where the player killed, died and walked comes from this many of the newest matches, whose summaries
        // stay in memory for it. Everything else covers every saved match.
        constexpr std::size_t SpotsMatches = 200;
        // The newest matches, read ahead of the rest as History waits on them: enough to fill it even where most have no
        // result and take no row.
        constexpr std::size_t FirstMatches = 64;
        // How many threads aside help read the rest, each only with this many matches to read.
        constexpr std::size_t MostHelpers = 7;
        constexpr std::size_t MatchesPerHelper = 16;
        constexpr auto Retry = std::chrono::seconds(1);
        constexpr int MaximumTries = 30;

        struct MetInMatch {
            int id = 0;
            std::string name;
            std::string champion;
            bool together = false;
            std::uint64_t killsOn = 0;
            std::uint64_t deathsTo = 0;
            bool flagged = false;
        };

        // What the summary takes from one match, so that its file is read once however long the history gets.
        struct Digest {
            MatchRow row;
            bool hasLocal = false;
            int profile = 0;
            std::uint64_t hits = 0;
            std::uint64_t shots = 0;
            std::array<double, EquipSlots> damageByAbility{};
            std::vector<MetInMatch> met;
        };

        struct CachedMatch {
            fs::file_time_type written;
            // Null for a file that can't be read.
            std::shared_ptr<const Digest> digest;
            // Kept for the newest matches only.
            std::shared_ptr<const Snapshot> snapshot;
        };

        const Player* LocalPlayer(const Snapshot& s) {
            return s.LocalPlayer();
        }

        bool Flagged(const Player& p) {
            return p.combat.detection == Detection::Suspicious || p.combat.detection == Detection::Cheater;
        }

        std::shared_ptr<const Digest> MakeDigest(const fs::path& path, const Snapshot& s) {
            auto digest = std::make_shared<Digest>();
            MatchRow& row = digest->row;
            row.path = path;
            row.streamsFile = s.streamsFile;
            row.matchId = s.matchId;
            row.map = s.map;
            row.finishedAt = s.finishedAt;
            row.seconds = s.seconds;
            row.result = MatchResult(s);
            if (const auto points = Points(s)) {
                row.points = points->first;
                row.otherPoints = points->second;
            }

            const Player* local = LocalPlayer(s);
            const int ownTeam = local ? local->team : s.players.empty() ? -1 : s.players.begin()->second.team;
            for (const auto& [id, p] : s.players) {
                // Bots and players without an account have a negative ID, new in each match.
                if (!p.local && (!p.name.empty() || !p.champion.empty())) row.players.push_back({id, p.name, Text::Lower(p.name) + (id > 0 ? " " + std::to_string(id) : std::string{}), p.champion, p.team == ownTeam, Flagged(p) ? p.combat.detection : Detection::Unavailable, p.teamPlace});
                if (!Flagged(p)) continue;
                ++row.flagged;
                row.worstFlag = (std::max)(row.worstFlag, p.combat.detection);
            }

            if (!local) return digest;

            digest->hasLocal = true;
            digest->profile = local->profile;
            row.champion = local->champion;
            row.localId = local->id;
            row.items = local->shop;
            row.kills = local->scores.kills;
            row.deaths = local->scores.deaths;
            row.assists = local->scores.assists;
            row.damage = local->scores.damage;
            row.damageTaken = local->scores.EstimatedDamageTaken();
            row.healing = local->scores.healing;
            row.shielding = local->scores.shielding;
            row.objective = local->scores.objective;
            if (local->primaryHits <= local->primaryShots) {
                digest->hits = local->primaryHits;
                digest->shots = local->primaryShots;
            }
            digest->damageByAbility = local->damageByAbility;

            for (const auto& [id, p] : s.players) {
                if (id <= 0 || p.local) continue;

                MetInMatch met;
                met.id = id;
                met.name = p.name;
                met.champion = p.champion;
                met.together = p.team == local->team;
                if (const auto it = s.pairs.find({local->id, id}); it != s.pairs.end()) met.killsOn = it->second.kills;
                if (const auto it = s.pairs.find({id, local->id}); it != s.pairs.end()) met.deathsTo = it->second.kills;
                met.flagged = Flagged(p);
                digest->met.push_back(std::move(met));
            }
            return digest;
        }

        void AddResult(WinRecord& record, Result result) {
            record.wins += result == Result::Win;
            record.losses += result == Result::Loss;
        }

        std::vector<WinRecord> ByGames(std::map<std::string, WinRecord>& records, std::size_t limit) {
            std::vector<WinRecord> sorted;
            sorted.reserve(records.size());
            for (auto& [key, record] : records)
                sorted.push_back(std::move(record));

            std::stable_sort(sorted.begin(), sorted.end(), [](const WinRecord& a, const WinRecord& b) { return a.wins + a.losses > b.wins + b.losses; });
            if (sorted.size() > limit) sorted.resize(limit);
            return sorted;
        }

        void RecordChampion(std::map<std::string, ChampionRecord>& champions, const Digest& match) {
            const MatchRow& row = match.row;
            if (row.champion.empty()) return;

            auto& record = champions[row.champion];
            record.champion = row.champion;
            if (match.profile > 0) record.profile = match.profile;
            ++record.games;
            record.wins += row.result == Result::Win;
            record.losses += row.result == Result::Loss;
            record.kills += row.kills;
            record.deaths += row.deaths;
            record.assists += row.assists;
            record.damage += row.damage;
            record.healing += row.healing;
            record.shielding += row.shielding;
            record.seconds += row.seconds;
            record.hits += match.hits;
            record.shots += match.shots;
            if (row.seconds > 0) record.bestDamagePerMinute = (std::max)(record.bestDamagePerMinute, row.damage * 60.0 / row.seconds);
            for (std::size_t slot = 0; slot < record.damageByAbility.size(); ++slot)
                record.damageByAbility[slot] += match.damageByAbility[slot];
        }

        void RecordMetPlayers(std::map<int, MetPlayer>& met, const Digest& match) {
            const bool won = match.row.result == Result::Win;
            for (const MetInMatch& other : match.met) {
                auto& person = met[other.id];
                person.id = other.id;
                if (!other.name.empty()) person.name = other.name;
                if (!other.champion.empty()) person.champion = other.champion;
                ++person.games;
                (other.together ? (won ? person.winsWith : person.lossesWith) : (won ? person.winsAgainst : person.lossesAgainst))++;
                person.killsOn += other.killsOn;
                person.deathsTo += other.deathsTo;
                person.flagged += other.flagged;
            }
        }

        // Matches newest first, as the storage lists them: what was taken from each, and the newest whole.
        std::shared_ptr<const Summary> Summarize(const std::vector<std::shared_ptr<const Digest>>& matches, const std::vector<std::shared_ptr<const Snapshot>>& newest, std::size_t unreadable, bool complete) {
            auto summary = std::make_shared<Summary>();
            summary->loaded = true;
            summary->complete = complete;
            summary->unreadable = unreadable;
            summary->matches.reserve(matches.size());
            for (const auto& match : matches)
                summary->matches.push_back(match->row);

            std::map<std::string, ChampionRecord> champions;
            std::map<std::string, WinRecord> maps;
            std::array<WinRecord, 3> after{WinRecord{"After a win"}, WinRecord{"After one loss"}, WinRecord{"After 2+ losses"}};
            std::map<std::string, std::set<WalkedCell>> walked;
            int lossStreak = -1; // Unknown until the first result, oldest match first.

            for (const auto& match : newest) {
                const Snapshot& s = *match;
                auto& spots = summary->spots[s.map];
                for (const auto& cell : s.walked)
                    walked[s.map].insert(cell);

                const Player* local = LocalPlayer(s);
                if (!local) continue;

                for (const auto& kill : s.killLog) {
                    if (kill.victim == local->id) spots.deaths.push_back(kill.where);
                    if (kill.killer == local->id) spots.kills.push_back(kill.where);
                }
            }

            for (auto match = matches.rbegin(); match != matches.rend(); ++match) {
                const Digest& digest = **match;
                const MatchRow& row = digest.row;
                if (row.result == Result::Unknown) continue;

                summary->wins += row.result == Result::Win;
                summary->losses += row.result == Result::Loss;
                const int followed = lossStreak < 0 ? -1 : (std::min)(lossStreak, 2);
                if (followed >= 0) AddResult(after[followed], row.result);
                lossStreak = row.result == Result::Win ? 0 : (std::max)(lossStreak, 0) + 1;
                summary->run = row.result == Result::Win ? (std::max)(summary->run, 0) + 1 : (std::min)(summary->run, 0) - 1;

                if (!digest.hasLocal) continue;

                if (row.seconds > 0) summary->trend.push_back({row.damage * 60.0 / row.seconds, static_cast<std::size_t>(matches.rend() - match) - 1, followed});
                maps[row.map].name = row.map;
                AddResult(maps[row.map], row.result);
                RecordChampion(champions, digest);
                RecordMetPlayers(summary->met, digest);
            }

            summary->champions.reserve(champions.size());
            for (auto& [name, record] : champions)
                summary->champions.push_back(std::move(record));
            std::stable_sort(summary->champions.begin(), summary->champions.end(), [](const ChampionRecord& a, const ChampionRecord& b) { return a.games > b.games; });

            for (const auto& [id, person] : summary->met)
                summary->metRepeatedly += person.games > 1;

            summary->maps = ByGames(maps, 40);
            summary->afterResults.assign(after.begin(), after.end());
            for (auto& [map, cells] : walked)
                summary->spots[map].walked.assign(cells.begin(), cells.end());

            return summary;
        }

        void SetPriority([[maybe_unused]] int priority) {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), priority);
#endif
        }

        // While it stands, its thread works behind everything else, disk included, so that a match starting meanwhile
        // doesn't notice.
        class BackgroundMode {
        public:
            BackgroundMode() {
#ifdef _WIN32
                SetPriority(THREAD_MODE_BACKGROUND_BEGIN);
#endif
            }

            ~BackgroundMode() {
#ifdef _WIN32
                SetPriority(THREAD_MODE_BACKGROUND_END);
#endif
            }

            BackgroundMode(const BackgroundMode&) = delete;
            BackgroundMode& operator=(const BackgroundMode&) = delete;
        };

        // The saved matches being read, newest first, by the archive's worker and the threads that help it.
        class Reading {
        public:
            // `cache` holds what earlier reads kept: a file is read again only after it is rewritten.
            Reading(std::vector<fs::path> paths, std::map<fs::path, CachedMatch> cache) : paths_(std::move(paths)), cache_(std::move(cache)), slots_(paths_.size()) {}

            const std::vector<fs::path>& Paths() const {
                return paths_;
            }

            // Reads the newest match no thread has taken yet. False once all are taken.
            bool ReadNext() {
                std::size_t index = 0;
                {
                    std::scoped_lock lock(mutex_);
                    if (next_ == paths_.size()) return false;
                    index = next_++;
                }
                auto match = ReadMatch(paths_[index], index < SpotsMatches);
                {
                    std::scoped_lock lock(mutex_);
                    slots_[index] = {true, std::move(match)};
                }
                read_.notify_one();
                return true;
            }

            // The worker only, once for each match. Reads others while a helper is still at this one, so the history gets
            // read with no thread free to help. Empty for a file that is gone.
            std::optional<CachedMatch> Take(std::size_t index) {
                bool left = true;
                while (left && !IsRead(index))
                    left = ReadNext();
                std::unique_lock lock(mutex_);
                read_.wait(lock, [this, index] { return slots_[index].read; });
                return std::move(slots_[index].match);
            }

        private:
            struct Slot {
                bool read = false;
                std::optional<CachedMatch> match;
            };

            bool IsRead(std::size_t index) {
                std::scoped_lock lock(mutex_);
                return slots_[index].read;
            }

            std::optional<CachedMatch> ReadMatch(const fs::path& path, bool keepsSnapshot) const {
                std::error_code error;
                const auto written = fs::last_write_time(path, error);
                if (error) return std::nullopt;

                CachedMatch entry;
                const auto cached = cache_.find(path);
                if (cached != cache_.end() && cached->second.written == written && (!cached->second.digest || !keepsSnapshot || cached->second.snapshot)) {
                    entry = cached->second;
                } else {
                    // One still being recorded is saved once it is over.
                    if (path.extension() == L".wls" && StreamFile::Peek(path) == StreamFile::FileState::Busy) return std::nullopt;

                    // It takes seconds for a hundred matches while anything else uses the disk, so only in a match.
                    std::optional<BackgroundMode> background;
                    if (!keepsSnapshot && GameFiles::MatchIsPlayed()) background.emplace();
                    entry.written = written;
                    auto snapshot = std::make_shared<Snapshot>();
                    if (Storage::Load(path, *snapshot, Storage::Contents::Summary)) {
                        entry.digest = MakeDigest(path, *snapshot);
                        entry.snapshot = std::move(snapshot);
                    }
                }
                if (!keepsSnapshot) entry.snapshot.reset();
                return entry;
            }

            const std::vector<fs::path> paths_;
            const std::map<fs::path, CachedMatch> cache_;
            std::mutex mutex_;
            std::condition_variable read_;
            std::size_t next_ = 0;
            std::vector<Slot> slots_;
        };

        // Reads one match on a thread aside, then goes to the back of the line there, where the page's pictures wait too. In
        // a match those threads are few and the killcam's.
        void HelpRead(std::shared_ptr<Reading> reading) {
            GameFiles::RunAside([reading = std::move(reading)] {
                if (!GameFiles::MatchIsPlayed() && reading->ReadNext()) HelpRead(reading);
            });
        }

        // Saves and compactions go through atomic renames, so an abrupt process exit leaves whole files.
        class Service {
        public:
            // Never destroyed: its worker thread can outlast static destructors.
            static Service& Instance() {
                static Service& service = *new Service;
                return service;
            }

            void Refresh() {
                {
                    std::scoped_lock lock(mutex_);
                    dirty_ = true;
                    LaunchPinnedWorker(running_, [this] { Run(); });
                }
                wake_.notify_all();
            }

            void Save(std::shared_ptr<const Snapshot> snapshot) {
                {
                    std::scoped_lock lock(mutex_);
                    toSave_.push_back(std::move(snapshot));
                }
                Refresh();
            }

            std::shared_ptr<const Summary> Read() const {
                return summary_.load(std::memory_order_acquire);
            }

            void Open(fs::path path) {
                {
                    std::scoped_lock lock(mutex_);
                    toOpen_ = std::move(path);
                    wakeUp_ = true;
                    LaunchPinnedWorker(running_, [this] { Run(); });
                }
                wake_.notify_all();
            }

            std::shared_ptr<const Opened> TakeOpened() {
                if (!opened_.load(std::memory_order_relaxed)) return nullptr;
                return opened_.exchange(nullptr, std::memory_order_acq_rel);
            }

        private:
            struct Saving {
                std::shared_ptr<const Snapshot> snapshot;
                int tries = 0;
            };

            struct Compaction {
                fs::path path;
                int tries = 0;
            };

            // Gives up the thread once nothing is left to do, so the next request starts a new one.
            void Run() {
                while (true) {
                    std::vector<std::shared_ptr<const Snapshot>> toSave;
                    fs::path toOpen;
                    bool refresh = false;
                    {
                        std::unique_lock lock(mutex_);
                        const auto woken = [this] { return dirty_ || wakeUp_; };
                        const bool waiting = !toCompact_.empty() || !saving_.empty();
                        if (waiting) wake_.wait_for(lock, Retry, woken);
                        if (!woken() && !waiting) {
                            running_ = false;
                            return;
                        }
                        refresh = std::exchange(dirty_, false);
                        wakeUp_ = false;
                        toSave.swap(toSave_);
                        toOpen.swap(toOpen_);
                    }

                    if (!toOpen.empty()) {
                        auto opened = std::make_shared<Opened>();
                        opened->path = toOpen;
                        auto snapshot = std::make_shared<Snapshot>();
                        if (Storage::Load(toOpen, *snapshot)) opened->snapshot = std::move(snapshot);
                        opened_.store(std::move(opened), std::memory_order_release);
                    }

                    for (auto& snapshot : toSave) {
                        // The newest of a match has all that the ones before it had.
                        std::erase_if(saving_, [&snapshot](const Saving& older) { return older.snapshot->saveFile == snapshot->saveFile; });
                        saving_.push_back({std::move(snapshot)});
                    }
                    if (SaveWaiting()) refresh = true;

                    if (refresh) RefreshSummary();
                    // Seconds of work and a lot of memory, which can wait for the match to end. Saving it comes by here again.
                    if (GameFiles::MatchIsPlayed()) continue;
                    // Opens every recording, so only once the saved matches are there to see.
                    if (!std::exchange(recovered_, true) && RemoveLeftovers()) RefreshSummary();
                    CompactQueued();
                }
            }

            // True once a match was saved.
            bool SaveWaiting() {
                bool any = false;
                std::erase_if(saving_, [&](Saving& waiting) {
                    const auto& match = *waiting.snapshot;
                    const auto path = Storage::Directory() / fs::path(match.saveFile);
                    std::error_code error;
                    // Deleted since it was first saved, and must not come back with a late result.
                    if (saved_.contains(match.saveFile) && !fs::exists(path, error)) return true;

                    const bool lastTry = ++waiting.tries >= MaximumTries;
                    const auto result = Storage::Save(match, Storage::Directory(), lastTry);
                    if (result == Storage::Saved::Later) return lastTry;
                    if (result == Storage::Saved::Failed) return true;

                    any = true;
                    saved_.insert(match.saveFile);
                    // A later save of the same match finds this done, and it costs one header.
                    if (!match.streamsFile.empty()) QueueCompaction(path);
                    return true;
                });
                return any;
            }

            void QueueCompaction(const fs::path& path) {
                if (std::none_of(toCompact_.begin(), toCompact_.end(), [&path](const Compaction& queued) { return queued.path == path; })) toCompact_.push_back({path});
            }

            // Whatever a crash left: the temporary file of a compaction, and any file still in its
            // live form that nothing is writing, which History shows as it is. One that can't show anything has nothing
            // to keep. True if any went that way.
            bool RemoveLeftovers() {
                bool removed = false;
                const auto matches = Storage::List(Storage::Directory());
                for (const auto& path : Storage::ListStreamFiles(Storage::Directory())) {
                    std::error_code error;
                    if (path.extension() != L".wls") {
                        fs::remove(path, error);
                        continue;
                    }

                    const auto state = StreamFile::Peek(path);
                    // The recording of an older build's save isn't a match of its own.
                    const bool alone = std::find(matches.begin(), matches.end(), path) != matches.end();
                    if (state == StreamFile::FileState::Unreadable || (state == StreamFile::FileState::Live && alone && NothingToShow(path))) {
                        removed |= fs::remove(path, error);
                    } else if (state == StreamFile::FileState::Live) {
                        QueueCompaction(path);
                    }
                }
                return removed;
            }

            // The recorder writes from a match's start, so a crash can leave one cut off before it was worth keeping.
            static bool NothingToShow(const fs::path& path) {
                StreamFile::Outline outline;
                if (!StreamFile::ReadOutline(path, outline)) return false;
                Snapshot match;
                return outline.summary.empty() || (!outline.ended && Storage::Load(path, match, Storage::Contents::Summary) && !Storage::WorthSaving(match));
            }

            void CompactQueued() {
                if (toCompact_.empty()) return;

                const BackgroundMode background;
                std::erase_if(toCompact_, [](Compaction& queued) {
                    const auto state = StreamFile::Compact(queued.path);
                    // The recorder may still be closing the file, or still about to make it. Nothing is
                    // lost by giving up: a file left in its live form is picked up at the next start.
                    if (state == StreamFile::FileState::Busy || state == StreamFile::FileState::Missing) return ++queued.tries >= MaximumTries;
                    return true;
                });
            }

            // Every saved match, newest first. While they are read for the first time, what is read so far shows from the
            // first match on, and again each time the matches, or those with a result, have doubled.
            void RefreshSummary() {
                std::vector<std::shared_ptr<const Digest>> matches;
                std::vector<std::shared_ptr<const Snapshot>> newest;
                std::map<fs::path, CachedMatch> kept;
                std::size_t unreadable = 0;
                std::size_t withResult = 0;
                const bool firstRead = !Read()->complete;

                // A page waits on the first rows, which a busy game would hold up at the worker's own priority.
                if (firstRead) SetPriority(NormalPriority);

                const std::size_t cached = cache_.size();
                const auto reading = std::make_shared<Reading>(Storage::List(Storage::Directory()), std::move(cache_));
                const auto& paths = reading->Paths();

                for (std::size_t index = 0; index < paths.size(); ++index) {
                    if (index == FirstMatches) {
                        SetPriority(LowestPriority);
                        const std::size_t left = paths.size() - (std::min)(paths.size(), (std::max)(cached, FirstMatches));
                        for (std::size_t helper = 0; helper < (std::min)(left / MatchesPerHelper, MostHelpers); ++helper)
                            HelpRead(reading);
                    }

                    auto entry = reading->Take(index);
                    if (!entry) continue;
                    const auto digest = entry->digest;
                    if (entry->snapshot) newest.push_back(entry->snapshot);
                    kept.emplace(paths[index], std::move(*entry));
                    if (!digest) {
                        ++unreadable;
                        continue;
                    }

                    matches.push_back(digest);
                    const bool hasResult = digest->row.result != Result::Unknown;
                    withResult += hasResult;
                    if (firstRead && (std::has_single_bit(matches.size()) || (hasResult && std::has_single_bit(withResult)))) summary_.store(Summarize(matches, newest, unreadable, false), std::memory_order_release);
                }
                SetPriority(LowestPriority);

                cache_ = std::move(kept);
                summary_.store(Summarize(matches, newest, unreadable, true), std::memory_order_release);
            }

            std::mutex mutex_;
            std::condition_variable wake_;
            bool dirty_ = false;
            bool wakeUp_ = false;
            bool running_ = false;
            std::vector<std::shared_ptr<const Snapshot>> toSave_;
            fs::path toOpen_;
            AtomicShared<const Summary> summary_{std::make_shared<const Summary>()};
            AtomicShared<const Opened> opened_;

            // Worker only. Recovery runs once for the process, on whichever thread comes first.
            std::map<fs::path, CachedMatch> cache_;
            std::vector<Saving> saving_;
            std::set<std::string> saved_;
            std::vector<Compaction> toCompact_;
            bool recovered_ = false;
        };

        ShopSlots ReadShop(const fs::path& streams, int player) {
            StreamFile::Contents contents;
            if (player == 0 || !StreamFile::Read(streams, contents)) return {};

            const StreamFile::Piece* newest = nullptr;
            for (const auto& piece : contents.pieces) {
                const auto& entry = piece.entry;
                if (entry.kind != static_cast<std::uint8_t>(StreamKind::Loadout) || entry.player != player || entry.count == 0 || entry.recordBytes == 0) continue;
                if (!newest || entry.first + entry.count > newest->entry.first + newest->entry.count) newest = &piece;
            }
            if (!newest) return {};

            // A build with a longer or shorter record: its fields come first, the rest stay zero.
            LoadoutRecord last{};
            const auto& entry = newest->entry;
            std::memcpy(&last, newest->records + std::size_t{entry.count - 1} * entry.recordBytes, (std::min<std::size_t>)(entry.recordBytes, sizeof last));
            return ShopSlots::Of(last);
        }

        // A recording is read whole for its items, so only for the rows asked for, one at a time and behind everything else.
        class ReplayShops {
        public:
            // Never destroyed: its worker thread can outlast static destructors.
            static ReplayShops& Instance() {
                static ReplayShops& shops = *new ReplayShops;
                return shops;
            }

            std::shared_ptr<const ShopSlots> Get(const MatchRow& row, int batch) {
                std::scoped_lock lock(mutex_);
                const auto [read, added] = read_.try_emplace(row.path);
                if (!added) return read->second;
                asked_.push_back({Storage::Directory() / row.streamsFile, row.path, row.localId, batch});
                LaunchPinnedWorker(running_, [this] { Run(); });
                return nullptr;
            }

        private:
            struct Ask {
                fs::path streams;
                fs::path match;
                int player = 0;
                int batch = 0;
            };

            void Run() {
                while (true) {
                    Ask ask;
                    {
                        std::scoped_lock lock(mutex_);
                        if (asked_.empty()) {
                            running_ = false;
                            return;
                        }
                        // The first asked of the latest batch.
                        auto next = asked_.begin();
                        for (auto each = asked_.begin(); each != asked_.end(); ++each)
                            if (each->batch > next->batch) next = each;
                        ask = std::move(*next);
                        asked_.erase(next);
                    }
                    auto shop = std::make_shared<const ShopSlots>(ReadShop(ask.streams, ask.player));
                    std::scoped_lock lock(mutex_);
                    read_[ask.match] = std::move(shop);
                }
            }

            std::mutex mutex_;
            std::vector<Ask> asked_;
            // Null while asked for and not yet read.
            std::map<fs::path, std::shared_ptr<const ShopSlots>> read_;
            bool running_ = false;
        };
    } // namespace

    Result MatchResult(const Snapshot& s) {
        const Player* local = LocalPlayer(s);
        if (!local || local->team < 0) return Result::Unknown;

        int winner = s.winningTeam;
        if (winner < 0 && s.completed && s.teamScores.size() == 2) {
            const auto first = s.teamScores.begin();
            const auto second = std::next(first);
            if (first->second != second->second) winner = first->second < second->second ? first->first : second->first;
        }

        if (winner < 0) return Result::Unknown;
        return winner == local->team ? Result::Win : Result::Loss;
    }

    std::optional<std::pair<int, int>> Points(const Snapshot& s) {
        const Player* local = LocalPlayer(s);
        if (!local || s.teamScores.size() != 2 || !s.teamScores.contains(local->team)) return std::nullopt;

        // The game counts the points each team still needs, down from the mode's goal.
        int goal = s.map.starts_with("td_") ? 40 : s.map.starts_with("on_") ? 1 : 4;
        int theirs = 0;
        for (const auto& [team, remaining] : s.teamScores) {
            goal = (std::max)(goal, remaining);
            if (team != local->team) theirs = remaining;
        }
        const std::pair points{goal - s.teamScores.at(local->team), goal - theirs};
        // Some saved scores have the winners on 0; a score that disagrees with the result is left out.
        if (s.winningTeam >= 0 && (s.winningTeam == local->team ? points.first <= points.second : points.first >= points.second)) return std::nullopt;
        return points;
    }

    void Refresh() {
        Service::Instance().Refresh();
    }

    void Save(std::shared_ptr<const Snapshot> snapshot) {
        Service::Instance().Save(std::move(snapshot));
    }

    std::shared_ptr<const Summary> Read() {
        return Service::Instance().Read();
    }

    void Open(std::filesystem::path path) {
        Service::Instance().Open(std::move(path));
    }

    std::shared_ptr<const Opened> TakeOpened() {
        return Service::Instance().TakeOpened();
    }

    std::shared_ptr<const ShopSlots> ItemsFromReplay(const MatchRow& row, int batch) {
        static const std::shared_ptr<const ShopSlots> none = std::make_shared<const ShopSlots>();
        if (row.streamsFile.empty() || row.localId == 0) return none;
        return ReplayShops::Instance().Get(row, batch);
    }
} // namespace MatchLedger::Archive
