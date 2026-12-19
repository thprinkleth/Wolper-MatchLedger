#include "Model/MatchLedgerPlayOfTheGame.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <utility>
#include "Support/MatchLedgerMath.h"
#include "Support/MatchLedgerWorker.h"

namespace MatchLedger::PlayOfTheGame {
    namespace {

        // Scoring weights: a kill is the unit (100); all other contributions are capped fractions.
        constexpr double KillPoints = 100.0;
        constexpr double AssistPoints = 20.0;
        constexpr double OutnumberedPoints = 0.35;
        constexpr int OutnumberedMost = 4;
        constexpr double LowHealthPoints = 0.5;
        constexpr double HurtPoints = 0.2;
        constexpr double LowHealthShare = 0.35;
        constexpr double HurtShare = 0.6;
        constexpr double StreakPoints = 0.3;
        constexpr double StreakPerExtra = 0.1;
        constexpr double StreakMost = 0.6;
        constexpr int StreakFrom = 3;
        constexpr double UltimateTargetPoints = 0.2;
        constexpr double LeaderPoints = 0.15;
        // An ultimate makes its kills easier, so they count for less than kills made without one.
        constexpr double UltimateKillShare = 0.75;
        constexpr double ContestPoints = 0.25;
        constexpr double UltimateReach = 5.0;
        constexpr double HardestKill = 2.0;
        constexpr double EarnedReach = 6.0;
        constexpr double EarnedFloor = 0.5;
        constexpr double EarnedSlope = 1.0;
        constexpr double LeftPoints = 0.25;
        constexpr double ClutchEarned = 0.4;
        constexpr double ChainGap = 6.0;
        constexpr double ChainPoints = 80.0;
        constexpr double ClutchPoints = 120.0;
        constexpr double LastStandPoints = 100.0;
        constexpr double DamageOnKilled = 20.0;
        constexpr double DamageOther = 6.0;
        constexpr double DamageMost = 60.0;
        constexpr double ObjectivePoints = 80.0;
        constexpr double RoundEndReach = 3.0;
        constexpr double ObjectiveHold = 2.5;
        constexpr double SurvivedPoints = 20.0;
        constexpr double DiedPoints = -20.0;
        constexpr double HeldOnPoints = 40.0;
        constexpr double HeldOnShare = 0.8;

        // Play clip window bounds on the recording clock.
        constexpr double LeadIn = 3.0;
        constexpr double Tail = 2.5;
        constexpr double ShownTail = 1.0;
        constexpr double PlayGap = 8.0;
        constexpr double LongestCore = 20.0;
        constexpr double ShortestPlay = 8.0;
        constexpr double LongestPlay = 25.0;
        constexpr double PreRoll = 1.0;
        constexpr double EngageGap = 3.0;
        constexpr double MostLeadIn = 10.0;
        constexpr double LateKills = 3.5;
        constexpr double FightRadius = 2000.0;
        constexpr float FreshPoint = 1.0f;
        constexpr std::size_t KeptRecordings = 4;
        constexpr std::size_t CapturePoints = 4;
        // A play holds a handful of kills and a fight's seconds a couple of thousand records. Each play is weighed
        // against its records, so a recording with far more would keep the worker going for hours.
        constexpr std::size_t MostPlayKills = 16;
        constexpr std::size_t MostRecordsRead = std::size_t{1} << 14;

        template<class T>
        std::span<const T> Between(std::span<const T> stream, double from, double to) {
            const auto found = Window(stream, static_cast<float>(from), static_cast<float>(to));
            return found.first((std::min)(found.size(), MostRecordsRead));
        }

        bool Live(const ObjectiveRecord& record) {
            constexpr std::uint32_t AnyGates = ObjectiveGatesOpen | ObjectiveAttackerGatesOpen | ObjectiveDefenderGatesOpen;
            return (record.flags & ObjectiveGatesOpenedOnce) && !(record.flags & (ObjectiveRoundEnding | ObjectiveMatchOver)) && (record.flags & AnyGates);
        }

        const Span* SpanAt(std::span<const Span> spans, double clock) {
            const auto after = std::upper_bound(spans.begin(), spans.end(), clock, [](double at, const Span& span) { return at < span.start; });
            return after == spans.begin() ? nullptr : &*std::prev(after);
        }

        double RecordingEnd(const Snapshot& s) {
            double end = s.seconds;
            if (s.streams && !s.streams->Objective().View().empty()) end = (std::max)(end, static_cast<double>(s.streams->Objective().View().back().at));
            if (!s.killLog.empty()) end = (std::max)(end, s.killLog.back().at);
            return end;
        }

        std::vector<Span> Rounds(const Snapshot& s) {
            const double end = RecordingEnd(s);
            const auto objective = s.streams ? s.streams->Objective().View() : std::span<const ObjectiveRecord>{};
            if (std::none_of(objective.begin(), objective.end(), [](const ObjectiveRecord& record) { return record.flags & ObjectiveGatesOpenedOnce; })) return {{0.0, end}};

            std::vector<Span> spans;
            bool live = false;
            double from = 0.0;
            float latest = -std::numeric_limits<float>::infinity();
            for (const ObjectiveRecord& record : objective) {
                // A record out of time order would open a round inside another.
                if (!(record.at >= latest)) continue;
                latest = record.at;
                const bool now = Live(record);
                if (now && !live) from = record.at;
                if (!now && live) spans.push_back({from, record.at});
                live = now;
            }
            if (live) spans.push_back({from, end, true});
            return spans;
        }

        class Reader {
        public:
            explicit Reader(const Snapshot& s) : s_(s), ids_(s.streams ? s.streams->PlayerIds() : std::span<const int>{}) {
                for (const KillEvent& kill : s.killLog) {
                    if (kill.killer != kill.victim) kills_[kill.killer].push_back(kill.at);
                    deaths_[kill.victim].push_back(kill.at);
                }
                for (const UltimateUse& use : s.ultimates) {
                    ultimates_[use.player].push_back(use.at);
                }
                for (auto* times : {&kills_, &deaths_, &ultimates_}) {
                    for (auto& [id, list] : *times) {
                        std::sort(list.begin(), list.end());
                    }
                }
            }

            const Snapshot& Match() const {
                return s_;
            }

            int SlotOf(int player) const {
                const auto found = std::find(ids_.begin(), ids_.end(), player);
                return found == ids_.end() ? -1 : static_cast<int>(found - ids_.begin());
            }

            int IdOf(std::uint8_t slot) const {
                return slot < ids_.size() ? ids_[slot] : 0;
            }

            int TeamOf(int player) const {
                const auto found = s_.players.find(player);
                return found == s_.players.end() ? -1 : found->second.team;
            }

            const PlayerStateRecord* StateAt(int player, double clock) const {
                const PlayerStreams* streams = s_.StreamsOf(player);
                return streams ? LastAt(streams->state.View(), static_cast<float>(clock)) : nullptr;
            }

            const TrackRecord* PointAt(int player, double clock) const {
                const PlayerStreams* streams = s_.StreamsOf(player);
                const auto* point = streams ? LastAt(streams->tracks.View(), static_cast<float>(clock)) : nullptr;
                return point && clock - point->at <= FreshPoint ? point : nullptr;
            }

            const VitalsRecord* VitalsAt(int player, double clock) const {
                const PlayerStreams* streams = s_.StreamsOf(player);
                return streams ? LastAt(streams->vitals.View(), static_cast<float>(clock)) : nullptr;
            }

            double HealthShare(int player, double clock) const {
                const auto* vitals = VitalsAt(player, clock);
                return !vitals || !vitals->maxHealth ? 1.0 : static_cast<double>(vitals->health) / vitals->maxHealth;
            }

            double MaxHealth(int player, double clock) const {
                const auto* vitals = VitalsAt(player, clock);
                return vitals ? vitals->maxHealth : 0.0;
            }

            int KillsBefore(int player, double clock) const {
                const auto times = Times(kills_, player);
                return static_cast<int>(std::lower_bound(times.begin(), times.end(), clock) - times.begin());
            }

            bool DiedBetween(int player, double from, double to) const {
                const auto times = Times(deaths_, player);
                const auto at = std::lower_bound(times.begin(), times.end(), from);
                return at != times.end() && *at <= to;
            }

            double PreviousEvent(int player, double clock) const {
                return (std::max)(Previous(kills_, player, clock), Previous(deaths_, player, clock));
            }

            bool UsedUltimate(int player, double clock) const {
                const auto times = Times(ultimates_, player);
                const auto at = std::lower_bound(times.begin(), times.end(), clock - UltimateReach);
                return at != times.end() && *at <= clock;
            }

            bool LeadsTeam(int victim, double clock) const {
                const int kills = KillsBefore(victim, clock);
                const int team = TeamOf(victim);
                if (kills == 0) return false;
                for (const auto& [id, player] : s_.players) {
                    if (id != victim && player.team == team && KillsBefore(id, clock) > kills) return false;
                }
                return true;
            }

            int Outnumbered(int player, double clock) const {
                const TrackRecord* at = PointAt(player, clock);
                if (!at) return 0;

                const int team = TeamOf(player);
                int allies = 1;
                int opponents = 0;
                const Math::Vec3 origin{at->x, at->y, at->z};
                for (const auto& [id, other] : s_.players) {
                    if (id == player || other.team < 0) continue;
                    const auto* state = StateAt(id, clock);
                    const TrackRecord* point = PointAt(id, clock);
                    if (!point || (state && (state->flags & (StateDead | StateDisconnected)))) continue;
                    if (Math::Distance(origin, {point->x, point->y, point->z}) > FightRadius) continue;
                    ++(other.team == team ? allies : opponents);
                }
                return (std::min)(OutnumberedMost, (std::max)(0, opponents - allies));
            }

            bool LastStand(int player, double clock) const {
                const int team = TeamOf(player);
                if (team < 0) return false;

                bool teammates = false;
                for (const auto& [id, other] : s_.players) {
                    if (id == player || other.team != team) continue;
                    teammates = true;
                    const auto* state = StateAt(id, clock);
                    if (!state || !(state->flags & (StateDead | StateDisconnected))) return false;
                }
                return teammates;
            }

            bool Contesting(int player, double clock) const {
                const auto* state = StateAt(player, clock);
                if (!state || (state->flags & StateDead) || !(state->flags & (StateNearPoint | StateNearPayload))) return false;

                const auto* objective = s_.streams ? LastAt(s_.streams->Objective().View(), static_cast<float>(clock)) : nullptr;
                if (!objective) return false;
                if (objective->flags & (ObjectiveOvertime | ObjectivePointOvertime)) return true;

                for (std::size_t index = 0; index < objective->pointCount && index < CapturePoints; ++index) {
                    if (objective->points[index].contesting != 0xff) return true;
                }
                return false;
            }

            // Share of victim max health+shield dealt by killer in the seconds before the kill.
            double EarnedShare(int killer, int victim, double at) const {
                const int source = SlotOf(killer);
                const int target = SlotOf(victim);
                const auto* vitals = VitalsAt(victim, at);
                if (source < 0 || target < 0 || !vitals) return 1.0;

                const double health = static_cast<double>(vitals->maxHealth) + vitals->maxShield;
                if (health <= 0.0) return 1.0;

                double dealt = 0.0;
                for (const CombatRecord& record : Between(s_.streams->Combat().View(), at - EarnedReach, at)) {
                    if (record.code == static_cast<std::uint8_t>(EventCode::Hit) && record.source == source && record.target == target) dealt += record.amount;
                }
                return (std::min)(1.0, dealt / health);
            }

            double FightStart(int player, double kill) const {
                const int slot = SlotOf(player);
                const int team = TeamOf(player);
                const double earliest = kill - MostLeadIn;
                std::vector<double> blows;

                if (slot >= 0) {
                    for (const CombatRecord& record : Between(s_.streams->Combat().View(), earliest, kill)) {
                        if (record.amount <= 0 || record.source == record.target) continue;
                        const bool dealt = record.code == static_cast<std::uint8_t>(EventCode::Hit) && record.source == slot && record.target != NoStreamPlayer;
                        const bool taken = record.code == static_cast<std::uint8_t>(EventCode::DamageReceived) && record.target == slot;
                        if (!dealt && !taken) continue;

                        const int other = TeamOf(IdOf(dealt ? record.target : record.source));
                        if (dealt ? other == team || other < 0 : other == team) continue;
                        blows.push_back(record.at);
                    }
                }

                const auto ultimates = Times(ultimates_, player);
                for (auto at = std::lower_bound(ultimates.begin(), ultimates.end(), earliest); at != ultimates.end() && *at <= kill; ++at) {
                    blows.push_back(*at);
                }

                std::sort(blows.begin(), blows.end());
                double start = kill;
                for (auto blow = blows.rbegin(); blow != blows.rend() && start - *blow <= EngageGap; ++blow) {
                    start = *blow;
                }
                return start;
            }

            bool NearObjective(int player, double from, double to) const {
                const PlayerStreams* streams = s_.StreamsOf(player);
                if (!streams) return false;
                const auto states = Between(streams->state.View(), from, to);
                return std::any_of(states.begin(), states.end(), [](const PlayerStateRecord& state) { return (state.flags & (StateNearPoint | StateNearPayload)) && !(state.flags & StateDead); });
            }

            double DamageTaken(int player, double from, double to) const {
                const int slot = SlotOf(player);
                if (slot < 0) return 0.0;
                double taken = 0.0;
                for (const CombatRecord& record : Between(s_.streams->Combat().View(), from, to)) {
                    if (record.code == static_cast<std::uint8_t>(EventCode::DamageReceived) && record.target == slot) taken += record.amount;
                }
                return taken;
            }

            bool OnObjectiveAtDecisiveMoment(int player, double from, double to) const {
                const auto objective = s_.streams->Objective().View();
                const auto during = Between(objective, from, to + RoundEndReach);
                const bool overtime = std::any_of(during.begin(), during.end(), [](const ObjectiveRecord& record) { return record.flags & (ObjectiveOvertime | ObjectivePointOvertime); });

                constexpr std::uint32_t Ended = ObjectiveRoundEnding | ObjectiveMatchOver;
                bool ended = false;
                for (std::size_t index = 1; index < during.size(); ++index) {
                    if ((during[index].flags & Ended) && !(during[index - 1].flags & Ended)) ended = true;
                }
                return (overtime || ended) && NearObjective(player, to - ObjectiveHold, to + RoundEndReach);
            }

        private:
            static std::span<const double> Times(const std::map<int, std::vector<double>>& times, int player) {
                const auto found = times.find(player);
                return found == times.end() ? std::span<const double>{} : std::span<const double>(found->second);
            }

            static double Previous(const std::map<int, std::vector<double>>& times, int player, double clock) {
                const auto list = Times(times, player);
                const auto at = std::lower_bound(list.begin(), list.end(), clock);
                return at == list.begin() ? -std::numeric_limits<double>::infinity() : *std::prev(at);
            }

            const Snapshot& s_;
            std::span<const int> ids_;
            std::map<int, std::vector<double>> kills_;
            std::map<int, std::vector<double>> deaths_;
            std::map<int, std::vector<double>> ultimates_;
        };

        struct Moment {
            const KillEvent* kill = nullptr;
            double value = 0.0;
            bool clutch = false;
            bool shutdown = false;
            bool ultimate = false;
            bool lastStand = false;
        };

        Moment ReadMoment(const Reader& reader, int player, const KillEvent& kill) {
            Moment moment;
            moment.kill = &kill;

            const double before = kill.at - 0.25;
            const auto* victim = reader.StateAt(kill.victim, before);
            double harder = 0.0;
            if (victim) {
                if (victim->streak >= StreakFrom) {
                    moment.shutdown = true;
                    harder += (std::min)(StreakMost, StreakPoints + StreakPerExtra * (victim->streak - StreakFrom));
                }
                if (UltReady(*victim)) harder += UltimateTargetPoints;
            }
            if (reader.LeadsTeam(kill.victim, before)) harder += LeaderPoints;

            const int outnumbered = reader.Outnumbered(player, before);
            harder += OutnumberedPoints * outnumbered;

            const double health = reader.HealthShare(player, kill.at);
            if (health <= LowHealthShare)
                harder += LowHealthPoints;
            else if (health <= HurtShare)
                harder += HurtPoints;

            const double earned = reader.EarnedShare(player, kill.victim, kill.at);
            moment.lastStand = reader.LastStand(player, before);
            moment.clutch = earned >= ClutchEarned && (outnumbered > 0 || health <= LowHealthShare || moment.lastStand);

            moment.ultimate = reader.UsedUltimate(player, kill.at);
            if (reader.Contesting(kill.victim, before)) harder += ContestPoints;

            moment.value = KillPoints * (std::min)(HardestKill, 1.0 + harder) * (std::min)(1.0, EarnedFloor + EarnedSlope * earned);
            if (moment.ultimate) moment.value *= UltimateKillShare;
            if (victim && (victim->flags & StateDisconnected)) moment.value *= LeftPoints;
            return moment;
        }

        std::vector<Moment> Moments(const Reader& reader, int player, int team, double from, double to) {
            std::vector<Moment> moments;
            for (const KillEvent& kill : reader.Match().killLog) {
                if (kill.killer != player || kill.victim == player || kill.at < from || kill.at > to) continue;
                const int victimTeam = reader.TeamOf(kill.victim);
                if (victimTeam >= 0 && victimTeam != team) moments.push_back(ReadMoment(reader, player, kill));
            }
            return moments;
        }

        Play Score(const Reader& reader, int player, double start, double end, std::span<const Moment> run) {
            Play play;
            play.player = player;
            play.start = start;
            play.end = end;

            double previous = -std::numeric_limits<double>::infinity();
            int chain = 0;
            for (const Moment& moment : run) {
                play.score += moment.value;
                ++play.kills;
                chain = moment.kill->at - previous <= ChainGap ? chain + 1 : 1;
                previous = moment.kill->at;
                play.chain = (std::max)(play.chain, chain);
                play.score += ChainPoints * (chain - 1);
                play.shutdowns += moment.shutdown;
                play.ultimateKills += moment.ultimate;
                play.clutches += moment.clutch;
                play.lastStand = play.lastStand || moment.lastStand;
            }

            if (play.clutches >= 2) play.score += ClutchPoints * (play.clutches - 1);
            if (play.lastStand) play.score += LastStandPoints;

            const int slot = reader.SlotOf(player);
            const int team = reader.TeamOf(player);
            if (slot >= 0) {
                for (const KillRecord& record : Between(reader.Match().streams->Kills().View(), start, end)) {
                    if (record.assist && record.killer == slot) ++play.assists;
                }
                for (const CombatRecord& record : Between(reader.Match().streams->Combat().View(), start, end)) {
                    if (record.source != slot || record.target == NoStreamPlayer || record.amount <= 0) continue;
                    if (record.code != static_cast<std::uint8_t>(EventCode::Hit)) continue;
                    const int other = reader.TeamOf(reader.IdOf(record.target));
                    if (other < 0 || other == team) continue;
                    play.damage += record.amount;
                    if (reader.DiedBetween(reader.IdOf(record.target), record.at, end)) play.damageOnKilled += record.amount;
                }
            }

            play.score += AssistPoints * play.assists;
            play.score += (std::min)(DamageMost, DamageOnKilled * play.damageOnKilled / 1000.0 + DamageOther * play.damage / 1000.0);

            play.objective = reader.OnObjectiveAtDecisiveMoment(player, start, end);
            if (play.objective) play.score += ObjectivePoints;

            const auto* last = reader.StateAt(player, end);
            play.survived = !reader.DiedBetween(player, start, end) && !(last && (last->flags & StateDead));
            play.score += play.survived ? SurvivedPoints : DiedPoints;

            play.damageTaken = reader.DamageTaken(player, start, end);
            const double maxHealth = reader.MaxHealth(player, end);
            play.heldOn = play.survived && maxHealth > 0.0 && play.damageTaken >= HeldOnShare * maxHealth;
            if (play.heldOn) play.score += HeldOnPoints;
            return play;
        }

        // A play runs from its start to its last kill, and starts after the player's kill before its first.
        bool SharesKills(const Play& a, const Play& b) {
            return a.player == b.player && a.start < b.end - ShownTail && b.start < a.end - ShownTail;
        }

        // Every player's plays, best first. A player may hold several, but no two that show the same kill.
        std::vector<Play> Ranked(const Snapshot& s, double from, double to) {
            std::vector<Play> candidates;
            if (!s.streams || to <= from) return candidates;

            const Reader reader(s);
            const auto spans = Rounds(s);
            for (const auto& [id, player] : s.players) {
                if (player.team < 0) continue;
                const auto moments = Moments(reader, id, player.team, from, to + LateKills);

                for (std::size_t last = 0; last < moments.size(); ++last) {
                    std::size_t first = last;
                    while (first > 0 && last - first + 1 < MostPlayKills) {
                        if (moments[first].kill->at - moments[first - 1].kill->at > PlayGap) break;
                        if (moments[last].kill->at - moments[first - 1].kill->at > LongestCore) break;
                        if (reader.DiedBetween(id, moments[first - 1].kill->at, moments[first].kill->at)) break;
                        --first;
                    }

                    const double firstKill = moments[first].kill->at;
                    const Span* round = SpanAt(spans, firstKill);
                    const double roundStart = round ? round->start : from;
                    const double end = moments[last].kill->at + Tail;
                    const double fightStart = (std::min)(firstKill - LeadIn, reader.FightStart(id, firstKill) - PreRoll);
                    const double start = (std::max)({roundStart, end - LongestPlay, (std::min)(fightStart, end - ShortestPlay), reader.PreviousEvent(id, firstKill) + 0.5});
                    if (end <= start) continue;

                    Play play = Score(reader, id, start, end, std::span(moments).subspan(first, last - first + 1));
                    play.end = moments[last].kill->at + ShownTail;
                    candidates.push_back(play);
                }
            }

            std::stable_sort(candidates.begin(), candidates.end(), [](const Play& a, const Play& b) { return a.score != b.score ? a.score > b.score : a.damageOnKilled > b.damageOnKilled; });
            std::vector<Play> ranked;
            for (const Play& play : candidates) {
                if (std::ranges::none_of(ranked, [&](const Play& kept) { return SharesKills(kept, play); })) ranked.push_back(play);
            }
            return ranked;
        }

        class Service {
        public:
            static Service& Instance() {
                static Service& service = *new Service;
                return service;
            }

            void Request(std::shared_ptr<const Snapshot> snapshot) {
                if (!snapshot || !snapshot->streams) return;
                const auto objective = snapshot->streams->Objective().View();
                const Key key{snapshot->finishedAt, snapshot->active, snapshot->killLog.size(), snapshot->players.size(), objective.empty() ? 0 : objective.back().flags};
                const Streams* recording = snapshot->streams.get();

                std::scoped_lock lock(mutex_);
                if (const auto waiting = asked_.find(recording); waiting != asked_.end() && waiting->second.key == key) return;
                if (working_ == recording && workingKey_ == key) return;
                if (std::ranges::any_of(done_, [&](const Done& kept) { return kept.streams.lock().get() == recording && kept.key == key; })) return;

                asked_[recording] = {key, std::move(snapshot)};
                LaunchPinnedWorker(running_, [this] { Run(); });
            }

            std::shared_ptr<const Plays> Read(const Streams* recording) {
                if (!recording) return nullptr;
                std::scoped_lock lock(mutex_);
                for (const auto& kept : done_) {
                    if (kept.streams.lock().get() == recording) return kept.plays;
                }
                return nullptr;
            }

        private:
            struct Key {
                std::int64_t finishedAt = 0;
                bool active = false;
                std::size_t kills = 0;
                std::size_t players = 0;
                std::uint32_t objective = 0;

                bool operator==(const Key&) const = default;
            };

            struct Asked {
                Key key;
                std::shared_ptr<const Snapshot> snapshot;
            };

            struct Done {
                std::weak_ptr<const Streams> streams;
                std::shared_ptr<const Plays> plays;
                Key key;
            };

            void Run() {
                while (true) {
                    std::shared_ptr<const Snapshot> snapshot;
                    Key key;
                    {
                        std::scoped_lock lock(mutex_);
                        if (asked_.empty()) {
                            running_ = false;
                            return;
                        }
                        const auto first = asked_.begin();
                        snapshot = std::move(first->second.snapshot);
                        key = first->second.key;
                        asked_.erase(first);
                        working_ = snapshot->streams.get();
                        workingKey_ = key;
                    }

                    auto plays = std::make_shared<Plays>();
                    Work(*snapshot, *plays);

                    std::scoped_lock lock(mutex_);
                    const Streams* recording = snapshot->streams.get();
                    working_ = nullptr;
                    std::erase_if(done_, [recording](const Done& kept) {
                        const auto locked = kept.streams.lock();
                        return !locked || locked.get() == recording;
                    });
                    done_.push_back({snapshot->streams, std::move(plays), key});
                    if (done_.size() > KeptRecordings) done_.erase(done_.begin());
                }
            }

            static void Work(const Snapshot& s, Plays& plays) {
                plays.spans = Rounds(s);
                plays.match = Ranked(s, 0.0, s.seconds);
                plays.rounds.reserve(plays.spans.size());
                for (const Span& span : plays.spans) {
                    plays.rounds.push_back(Ranked(s, span.start, span.end));
                }
            }

            std::mutex mutex_;
            bool running_ = false;
            std::map<const Streams*, Asked> asked_;
            const Streams* working_ = nullptr;
            Key workingKey_;
            std::vector<Done> done_;
        };

    } // namespace

    const std::vector<Play>& Plays::RoundAt(double clock) const {
        static const std::vector<Play> none;
        const Span* found = SpanAt(spans, clock);
        if (!found) return none;
        const auto index = static_cast<std::size_t>(found - spans.data());
        return index < rounds.size() ? rounds[index] : none;
    }

    const Play* Plays::RoundPlay(const std::vector<Play>& round) const {
        const auto shown = std::ranges::find_if(round, [&](const Play& play) { return match.empty() || !SharesKills(play, match.front()); });
        return shown == round.end() ? nullptr : &*shown;
    }

    void Request(std::shared_ptr<const Snapshot> snapshot) {
        Service::Instance().Request(std::move(snapshot));
    }

    std::shared_ptr<const Plays> Read(const Streams* recording) {
        return Service::Instance().Read(recording);
    }

} // namespace MatchLedger::PlayOfTheGame
