#include "Ui/MatchLedgerUiRewards.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

namespace MatchLedger::Ui::Detail {
    namespace {
        using Playback::Reward;
        using Playback::RewardNote;

        constexpr int ForHolding = 2;

        int FightPay(const Snapshot& s, const Playback::KillNote& note, Role role) {
            constexpr int ForKill = 30, ForEachOfStreak = 10;
            constexpr float FlankFactor = 1.3f, StreakEnds = 0.5f; // At most so long before the note of the death.
            const PlayerStreams* victim = s.StreamsOf(note.victim);
            const auto states = victim ? victim->state.View() : std::span<const PlayerStateRecord>{};
            const auto* before = LastAt(states, note.at - StreakEnds);
            if (!before) return 0;
            const int streak = std::ranges::max(Window(states, before->at, note.at), {}, &PlayerStateRecord::streak).streak;
            const int worth = ForKill + ForEachOfStreak * streak;
            if (note.assist) return worth / 2;
            return role == Role::Flank ? static_cast<int>(std::lround(static_cast<float>(worth) * FlankFactor)) : worth;
        }

        // A second of the game's clock, at which it pays for holding: when it came, and when it was read, a little later.
        struct ClockSecond {
            float at = 0;
            float read = 0;
        };

        // The clock stands in overtime, where its seconds go on.
        std::vector<ClockSecond> ClockSeconds(std::span<const ObjectiveRecord> objective, float until) {
            constexpr float Apart = 0.5f, ReadWithin = 0.25f;
            std::vector<ClockSecond> seconds;
            const auto goOnTo = [&seconds](float at) {
                while (!seconds.empty() && seconds.back().at + 1 + Apart < at)
                    seconds.push_back({seconds.back().at + 1, seconds.back().read + 1});
            };
            for (std::size_t index = 1; index < objective.size(); ++index) {
                const ObjectiveRecord& record = objective[index];
                const float at = std::clamp(record.clockEndsAt - record.clockLeft, record.at - ReadWithin, record.at);
                if (record.clockLeft == objective[index - 1].clockLeft || (!seconds.empty() && at - seconds.back().at < Apart)) continue;
                goOnTo(at);
                seconds.push_back({at, record.at});
            }
            goOnTo(until);
            return seconds;
        }

        // What holding the point or the payload pays at a second.
        std::optional<RewardNote> HoldPay(const Snapshot& s, const Player& player, float at) {
            constexpr int ForEachOpponent = 2;
            const auto stands = [&s, at](const Player& each, std::uint32_t where) {
                const PlayerStreams* streams = s.StreamsOf(each.id);
                const auto* state = streams ? LastAt(streams->state.View(), at) : nullptr;
                return state && (state->flags & where) && !(state->flags & StateDead);
            };
            const bool payload = stands(player, StateNearPayload);
            if (!payload && !stands(player, StateNearPoint)) return std::nullopt;
            const auto opponents = static_cast<int>(std::ranges::count_if(s.players, [&](const auto& each) { return each.second.team != player.team && stands(each.second, payload ? StateNearPayload : StateNearPoint); }));
            if (payload) return RewardNote{at, opponents ? Reward::PayloadContesting : Reward::PushPayload, 0, ForHolding};
            if (opponents) return RewardNote{at, Reward::PointContesting, 0, ForHolding + ForEachOpponent * opponents};
            return RewardNote{at, Reward::PointControl, 0, ForHolding};
        }

        // The pays of so many of the seconds, first of those at which the player surely held.
        std::vector<RewardNote> HoldPays(const Snapshot& s, const Player& player, std::span<const ClockSecond> seconds, int count) {
            std::vector<RewardNote> sure, unsure;
            for (const ClockSecond& second : seconds) {
                const auto came = HoldPay(s, player, second.at), read = HoldPay(s, player, second.read);
                if (came || read) (came && read ? sure : unsure).push_back(came ? *came : *read);
            }
            sure.insert(sure.end(), unsure.begin(), unsure.end());
            sure.resize(std::clamp<std::size_t>(count, 0, sure.size()));
            std::ranges::sort(sure, {}, &RewardNote::at);
            return sure;
        }

        // What the scoreboard pays for each 6,000 of: where of r_Scores it stands (by ESCORE_TYPE), and the hits and heals that make it up.
        struct Stepped {
            Reward what;
            int (*sum)(const ScoresRecord&);
            bool (*counts)(const CombatRecord&, std::uint8_t);
            std::optional<Role> twiceFor;
        };

        constexpr std::array<Stepped, 4> StepsPaid{{
            {Reward::DamageDealer, [](const ScoresRecord& scores) { return scores.values[16] + scores.values[17] + scores.values[18]; }, [](const CombatRecord& record, std::uint8_t self) { return HitCode(record) && record.source == self; }, Role::Damage},
            {Reward::Healer, [](const ScoresRecord& scores) { return scores.values[6]; }, [](const CombatRecord& record, std::uint8_t self) { return record.code == static_cast<std::uint8_t>(EventCode::Healed) && record.source == self && record.target != self; }, Role::Support},
            {Reward::Durable, [](const ScoresRecord& scores) { return scores.values[3] * (scores.values[8] + 1); }, [](const CombatRecord& record, std::uint8_t self) { return HitCode(record) && record.target == self; }},
            {Reward::StrongDefense, [](const ScoresRecord& scores) { return scores.values[21]; }, [](const CombatRecord&, std::uint8_t) { return false; }},
        }};

        // When a share of a rise was reached, by the records that make it up. Nothing where most of it is not recorded.
        std::optional<float> ReachedAt(std::span<const CombatRecord> records, float rise, float share, const auto& counts) {
            const float all = std::accumulate(records.begin(), records.end(), 0.0f, [&](float sum, const CombatRecord& record) { return counts(record) ? sum + record.amount : sum; });
            if (all < rise / 2) return std::nullopt;
            float sum = 0;
            for (const CombatRecord& record : records) {
                if (!counts(record)) continue;
                sum += record.amount;
                if (sum >= share * all) return record.at;
            }
            return std::nullopt;
        }

        std::vector<RewardNote> WorkOut(const Snapshot& s, const Player& player, std::span<const Playback::KillNote> notes) {
            constexpr std::size_t Earned = 11, HeldSeconds = 19;
            constexpr int StepEach = 6000, StepPay = 20, CapturePay = 300, ControlSaidFrom = 4;
            constexpr float CreditWithin = 0.5f, SameHit = 0.15f, CountedWithin = 1.2f, CapturedWithin = 5, ObjectiveLate = 0.25f;
            const PlayerStreams* own = s.StreamsOf(player.id);
            const auto objective = own ? s.streams->Objective().View() : std::span<const ObjectiveRecord>{};
            // The scores of bots in a deathmatch rise as if they had no role.
            const bool plain = player.id < 0 && !objective.empty() && Playback::DeathmatchMode(objective.front());
            const Role role = plain ? Role::Frontline : ChampionRole(player.champion);
            std::vector<RewardNote> fights;
            for (const auto& note : notes)
                if (note.killer == player.id && PlayerById(s, note.victim)) fights.push_back({note.at, note.assist ? Reward::Assist : Reward::Kill, note.victim, FightPay(s, note, role)});
            const auto scores = own ? own->scores.View() : std::span<const ScoresRecord>{};
            if (scores.empty()) return fights;

            const auto slot = static_cast<std::uint8_t>(SlotOfPlayer(s, player.id));
            const auto combat = s.streams->Combat().View();
            // Up to when a reading of the scores counts: a match server's to its moment, as one that a kill, an assist or a death
            // brought about.
            const auto countedTo = [&](std::size_t index) {
                constexpr std::array<std::size_t, 3> Fought{1, 2, 8};
                constexpr float ReadLate = 0.8f;
                const bool atOnce = s.byServer || (index && std::ranges::any_of(Fought, [&](std::size_t what) { return scores[index].values[what] != scores[index - 1].values[what]; }));
                return scores[index].at - (atOnce ? 0 : ReadLate);
            };
            const std::vector<ClockSecond> seconds = ClockSeconds(objective, scores.back().at);
            std::vector<RewardNote> rewards = fights, holds;
            // The scoreboard looks for steps as credits come, with another pay or else each second. Its line comes before the other
            // pay's, but after that of the kill whose damage made up the step.
            const auto noticed = [&](float reached) {
                constexpr float JustBefore = 0.001f;
                float at = reached + CreditWithin;
                for (const auto* paid : {&fights, &holds})
                    for (const RewardNote& pay : Window(std::span<const RewardNote>(*paid), reached - SameHit, reached + CreditWithin)) {
                        if (pay.what == Reward::Kill && pay.at <= reached + SameHit) return pay.at;
                        if (pay.at >= reached) at = (std::min)(at, pay.at - JustBefore);
                    }
                return at;
            };
            int control = 0;
            for (std::size_t index = 1; index < scores.size(); ++index) {
                const ScoresRecord& before = scores[index - 1];
                const ScoresRecord& now = scores[index];
                if (const int held = now.values[HeldSeconds] - before.values[HeldSeconds]; held > 0) {
                    const float from = (std::max)(before.at - CountedWithin, holds.empty() ? 0 : holds.back().at + SameHit);
                    const auto first = std::ranges::lower_bound(seconds, from, {}, &ClockSecond::at), last = std::ranges::upper_bound(seconds, now.at, {}, &ClockSecond::at);
                    int earned = now.values[Earned] - before.values[Earned];
                    for (RewardNote pay : HoldPays(s, player, std::span(first, last), held)) {
                        // An opponent near the point whom the game didn't count yet.
                        if (earned > 0 && pay.amount > earned) pay = {pay.at, Reward::PointControl, 0, ForHolding};
                        earned -= pay.amount;
                        holds.push_back(pay);
                        if (pay.what != Reward::PointControl)
                            rewards.push_back(pay);
                        else if ((control += pay.amount) >= ControlSaidFrom)
                            rewards.push_back({pay.at, pay.what, 0, std::exchange(control, 0)});
                    }
                }

                for (const Stepped& each : StepsPaid) {
                    const int from = each.sum(before), to = each.sum(now);
                    for (int step = from / StepEach + 1; step <= to / StepEach; ++step) {
                        const float rise = static_cast<float>(to - from), share = static_cast<float>(step * StepEach - from) / rise;
                        const float counted = countedTo(index - 1), counts = countedTo(index);
                        auto reached = ReachedAt(Window(combat, counted, counts), rise, share, [&](const CombatRecord& record) { return each.counts(record, slot); });
                        const auto fought = Window(std::span<const RewardNote>(fights), counted, now.at);
                        // The damage that isn't recorded is then likely the kill's.
                        if (!reached && each.what == Reward::DamageDealer && !fought.empty()) reached = fought.back().at;
                        const float at = noticed(reached.value_or(std::lerp(counted, counts, share)));
                        rewards.push_back({(std::min)(at, now.at), each.what, 0, each.twiceFor == role ? 2 * StepPay : StepPay});
                    }
                }

                if (now.values[Earned] - before.values[Earned] < CapturePay) continue;
                Playback::ObjectiveMoments(objective, now.at - CapturedWithin, now.at + ObjectiveLate, [&](const Playback::Moment& moment) {
                    if (moment.kind == Playback::MomentKind::PushStart && moment.team == player.team) rewards.push_back({moment.at, Reward::PointCaptured, 0, CapturePay});
                });
            }

            std::ranges::stable_sort(rewards, {}, &RewardNote::at);
            return rewards;
        }
    } // namespace

    std::span<const RewardNote> RewardsOf(const Snapshot& s, const Player& player, std::span<const Playback::KillNote> notes) {
        struct Lines {
            std::array<std::size_t, 3> recorded{}; // How many kills, scores and objective records they come from.
            std::vector<RewardNote> rewards;
        };

        struct Kept {
            std::weak_ptr<const Streams> streams;
            std::map<int, Lines> byPlayer;
        };

        static std::map<const Streams*, Kept> matches;
        std::erase_if(matches, [](const auto& match) { return match.second.streams.expired(); });
        Kept& kept = matches[s.streams.get()];
        kept.streams = s.streams;
        const PlayerStreams* own = s.StreamsOf(player.id);
        const std::array recorded{notes.size(), own ? own->scores.View().size() : 0, own ? s.streams->Objective().View().size() : 0};
        Lines& lines = kept.byPlayer[player.id];
        if (lines.recorded != recorded) lines = {recorded, WorkOut(s, player, notes)};
        return lines.rewards;
    }

} // namespace MatchLedger::Ui::Detail
