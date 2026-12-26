#include "FightView/MatchLedgerFightPoseInternal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <vector>
#include "Model/MatchLedgerPlayback.h"

namespace MatchLedger::FightPose {
    namespace Detail {
        namespace {
            // The clip that holds the whole body in a posture: Ride poses a mounted player once their mount is read, and
            // until then, and without one, they run.
            int PostureClip(const Stance& stance, int posture) {
                switch (static_cast<std::uint32_t>(posture)) {
                    case TrackPostureStunned:
                        return stance.stunned;
                    case TrackPostureScared:
                        return stance.feared;
                    case TrackPosturePulled:
                        return stance.pulled;
                    case TrackPostureFearLift:
                    case TrackPostureStasis:
                        return stance.lifted;
                    default:
                        return -1;
                }
            }

            int RecordedPosture(const TrackRecord& point) {
                return static_cast<int>((point.flags >> TrackPostureShift) & TrackPostureMask);
            }

            // The point the posture a point is in began at, as far back as its points go on from one another.
            int PostureFirst(std::span<const TrackRecord> points, int index) {
                // Longer than any clip that holds a posture, so a stretch needn't be walked to its start.
                constexpr int LongestWalk = 200;
                const int posture = RecordedPosture(points[index]);
                int first = index;
                while (first > 0 && index - first < LongestWalk && RecordedPosture(points[first - 1]) == posture && points[first].at - points[first - 1].at <= LongestTrackGap)
                    --first;
                return first;
            }

            // A clip into or out of a posture fades over its last bit.
            constexpr float PostureChangeFade = 0.15f;
        } // namespace

        // A posture the tree plays a stance of its own in, as Grohk's ultimate, null for one it doesn't.
        const ChampionMoves::PostureStance* TreePosture(std::span<const ChampionMoves::PostureStance> postures, const TrackRecord& point) {
            const int posture = RecordedPosture(point);
            const auto found = std::find_if(postures.begin(), postures.end(), [posture](const auto& each) { return each.posture == posture; });
            return found == postures.end() ? nullptr : &*found;
        }

        float PostureShownFrom(const Clips& clips, std::span<const ChampionMoves::PostureStance> postures, std::span<const TrackRecord> points, int index) {
            const auto* posture = TreePosture(postures, points[index]);
            return posture && posture->intro >= 0 ? points[PostureFirst(points, index)].at + SecondsOf(clips, posture->intro) - PostureChangeFade : -FLT_MAX;
        }

        // The tree's clip into such a posture as it begins, and back to the default one as it ends. With the stance, a
        // posture that held the whole body in one of its clips blends back out of it as the node blends between its
        // children, over the time of the child it blends to.
        void AddPostureChange(Pose& pose, const Clips& clips, std::span<const ChampionMoves::PostureStance> postures, std::span<const TrackRecord> points, int index, float clock, const Doings& doings, const Stance* stance) {
            const int now = RecordedPosture(points[index]);
            for (const auto& posture : postures) {
                const bool into = posture.posture == now;
                const int held = !stance || into || now != 0 || posture.outro >= 0 ? -1 : PostureClip(*stance, posture.posture);
                const int clip = into ? posture.intro : held >= 0 ? held : posture.outro;
                if (clip < 0 || (!into && now != 0)) continue;
                const float length = held >= 0 ? posture.blendToDefault : SecondsOf(clips, clip);
                int at = index;
                while (at > 0 && clock - points[at].at < length && RecordedPosture(points[at - 1]) == now)
                    --at;
                const bool changed = at > 0 && points[at].at - points[at - 1].at <= LongestTrackGap && (into || RecordedPosture(points[at - 1]) == posture.posture);
                const float since = clock - BeganAt(doings, points[at]);
                if (!changed || since >= length) continue;
                if (held >= 0)
                    AddLooped(pose, clips, held, clock - points[PostureFirst(points, at - 1)].at, 1 - Blended(length, since));
                else
                    pose.Add({clip, since, 1 - Eased(length - PostureChangeFade, length, since)});
            }
        }

        namespace {
            bool SoarDeviceFiring(const TrackRecord& point) {
                return (point.flags & TrackActiveF) != 0;
            }

            struct Spot {
                float x = 0, y = 0, z = 0, yaw = 0, at = 0, pitch = 0;
            };

            Spot SpotOf(const TrackRecord& point) {
                return {point.x, point.y, point.z, static_cast<float>(point.yaw), point.at, static_cast<float>(point.pitch)};
            }

            Spot Between(const TrackRecord& a, const TrackRecord& b, float time) {
                const float mix = (time - a.at) / (std::max)(0.001f, b.at - a.at);
                return {a.x + (b.x - a.x) * mix, a.y + (b.y - a.y) * mix, a.z + (b.z - a.z) * mix, a.yaw + std::remainder(static_cast<float>(b.yaw - a.yaw), 360.0f) * mix, time, a.pitch + (b.pitch - a.pitch) * mix};
            }

            // Where a player was near one of their points, going no further than that stretch of points.
            Spot SpotAt(std::span<const TrackRecord> points, int index, float time) {
                const int count = static_cast<int>(points.size());
                if (time >= points[index].at) {
                    for (; index + 1 < count && points[index + 1].at - points[index].at <= LongestTrackGap; ++index)
                        if (time <= points[index + 1].at) return Between(points[index], points[index + 1], time);
                } else {
                    for (; index > 0 && points[index].at - points[index - 1].at <= LongestTrackGap; --index)
                        if (time >= points[index - 1].at) return Between(points[index - 1], points[index], time);
                }
                return SpotOf(points[index]);
            }

            Motion MotionFrom(const Spot& from, const Spot& to, float yaw) {
                const float seconds = to.at - from.at;
                if (seconds <= 0) return {};
                const float dx = to.x - from.x, dy = to.y - from.y;
                const float heading = std::atan2(dy, dx) * 180 / std::numbers::pi_v<float>;
                return {std::sqrt(dx * dx + dy * dy) / seconds, std::remainder(heading - yaw, 360.0f), (to.z - from.z) / seconds, std::remainder(to.yaw - from.yaw, 360.0f) / seconds};
            }
        } // namespace

        // Read over a stretch of time either side of the moment: from one point to the next, a
        // player's direction changes far too often to show, and a blend can follow this without jumps.
        Motion MotionAt(std::span<const TrackRecord> points, int index, float clock, float yaw) {
            constexpr float Window = 0.25f;
            return MotionFrom(SpotAt(points, index, clock - Window), SpotAt(points, index, clock + Window), yaw);
        }

        float TravelledAt(const Track& track, int index, float clock) {
            if (index + 1 == static_cast<int>(track.points.size())) return track.travelled[index];
            const float at = track.points[index].at, span = track.points[index + 1].at - at;
            return track.travelled[index] + (track.travelled[index + 1] - track.travelled[index]) * (std::min)(1.0f, (clock - at) / (std::max)(0.001f, span));
        }

        float RunShare(float speed) {
            constexpr float RunningSpeed = 120;
            return Eased(StillSpeed, RunningSpeed, speed);
        }

        // As the tree's nodes tick it. The speed node goes over to the run while the player moves, and back as they stand, at
        // a steady pace each way. The direction node eases each part toward where the player
        // goes from where they face, straight ahead while they stand. Both start settled as the stance comes into the
        // tree and hold still while a climb takes its place, or a jump where the nodes aren't in the air's part of the tree.
        Running RunningAt(std::span<const TrackRecord> points, int index, float clock, const ChampionMoves::Gait& gait, bool inAir) {
            // By then nothing is left of what they did before.
            const float lookBack = (std::max)({1.0f, gait.toRun, gait.toStand, 5 / gait.turnRate});
            const auto joined = [&](int at) { return at > 0 && at < static_cast<int>(points.size()) && points[at].at > points[at - 1].at && points[at].at - points[at - 1].at <= LongestTrackGap; };
            const auto replaced = [&](int at) { return (Falling(points[at]) && !inAir) || Climbing(points[at]); };
            const auto ticks = [&](int at) { return joined(at) && !replaced(at); };
            // In degrees of the world, none for one no faster than `above`.
            const auto headingBetween = [&](int from, int to, float above) -> std::optional<float> {
                const float dx = points[to].x - points[from].x, dy = points[to].y - points[from].y;
                if (std::hypot(dx, dy) <= above * (points[to].at - points[from].at)) return std::nullopt;
                return std::atan2(dy, dx) * 180 / std::numbers::pi_v<float>;
            };
            // Over the stretch up to a point, and read with the ones beside it.
            const auto heading = [&](int at) { return headingBetween(at - 1, at, gait.above); };
            const auto sureHeading = [&](int at) { return headingBetween(ticks(at - 1) ? at - 2 : at - 1, ticks(at + 1) ? at + 1 : at, SurelyGoing); };

            while (replaced(index) && joined(index))
                clock = points[--index].at;
            int first = index;
            while (ticks(first) && clock - points[first].at < lookBack)
                --first;
            std::optional<float> lastSure;
            for (int at = first; !lastSure && ticks(at) && heading(at); --at)
                lastSure = sureHeading(at);

            Running running;
            running.toward[0] = 1;
            for (int at = first + 1; at <= index + 1 && ticks(at); ++at) {
                const TrackRecord &from = points[at - 1], &to = points[at];
                const float span = to.at - from.at, seconds = (std::min)(to.at, clock) - from.at;
                const auto headed = heading(at), sure = headed ? sureHeading(at) : std::nullopt;
                if (sure || !headed) lastSure = sure;
                const float toward = sure.value_or(headed.value_or(0));
                // Someone pushing against a wall slides along it and is put back again and again.
                const bool putBack = lastSure && std::abs(std::remainder(toward - *lastSure, 360.0f)) > 90;
                const bool going = headed && !putBack;
                const float yaw = from.yaw + std::remainder(static_cast<float>(to.yaw - from.yaw), 360.0f) * seconds / span / 2;
                const auto [one, other, toOther] = RunsToward(going ? toward - yaw : 0);

                const bool settled = at == first + 1;
                const float kept = settled || running.share <= 0 ? 0 : std::exp(-gait.turnRate * seconds);
                for (float& part : running.toward)
                    part *= kept;
                running.toward[static_cast<std::size_t>(one)] += (1 - kept) * (1 - toOther);
                running.toward[static_cast<std::size_t>(other)] += (1 - kept) * toOther;
                const float step = going ? seconds / (std::max)(gait.toRun, 0.001f) : -seconds / (std::max)(gait.toStand, 0.001f);
                running.share = settled ? (going ? 1.0f : 0.0f) : std::clamp(running.share + step, 0.0f, 1.0f);
            }
            return running;
        }

        float StrideAt(const Clips& clips, const std::array<int, ChampionMoves::RunDirections>& run, const ChampionMoves::Gait& gait, float time) {
            if (run[0] < 0) return 0;
            return Looped(1, time * gait.rate / (std::max)(SecondsOf(clips, run[0]), 0.01f));
        }

        namespace {
            float LeadInSeconds(const Clips& clips, const Stance& stance) {
                return (std::max)(SecondsOf(clips, stance.leadIn.run[0]) / stance.gait.rate, 0.01f);
            }

            float SettlingSeconds(const Clips& clips, const Stance& stance) {
                float seconds = 0;
                for (const int clip : stance.settling.clips)
                    seconds += SecondsOf(clips, clip);
                return seconds;
            }

            // Layers go over one another, so each of several clips goes in by its part of all there is with it.
            class Mixture {
            public:
                // Over a pose, with this much of all it will hold together, from a joint on or everywhere.
                Mixture(Pose& pose, float share, int startJoint = -1) : pose_(pose), held_(1 - share), startJoint_(startJoint) {}

                void Add(int clip, float at, float part) {
                    if (part < FaintestLayer) return;
                    held_ += part;
                    pose_.Add({clip, at, part / held_, startJoint_});
                }

            private:
                Pose& pose_;
                float held_;
                int startJoint_;
            };

            void AddStanding(Mixture& mixture, const Clips& clips, const Stance& stance, const Standing& standing, float share) {
                float into = standing.idle + SettlingSeconds(clips, stance);
                for (const int clip : stance.settling.clips) {
                    const float seconds = SecondsOf(clips, clip), over = Blended(stance.settling.blend, into - seconds);
                    mixture.Add(clip, std::clamp(into, 0.0f, seconds), share * (1 - over));
                    share *= over;
                    into -= seconds;
                }
                mixture.Add(stance.idle, Looped(SecondsOf(clips, stance.idle), into * stance.idleRate), share * (1 - standing.broken));
                mixture.Add(standing.breakClip, standing.breakTime, share * standing.broken);
            }
        } // namespace

        void AddLocomotion(Pose& pose, const Clips& clips, const Stance& stance, const Running& running, const Standing& standing, float runTime, float share, std::span<const Running> faster) {
            Mixture mixture(pose, share);
            const float runs = stance.run[0] < 0 ? 0 : stance.idle < 0 ? 1 : running.share;
            if (stance.idle >= 0) AddStanding(mixture, clips, stance, standing, share * (1 - runs));
            if (runs <= 0) return;

            const auto addRun = [&](const std::array<int, ChampionMoves::RunDirections>& run, float stride, const Running& going, float part) {
                if (part <= 0) return;
                for (std::size_t direction = 0; direction < run.size(); ++direction)
                    mixture.Add(run[direction], stride * SecondsOf(clips, run[direction]), share * part * going.toward[direction]);
            };
            // Each run has what the next faster one leaves of it.
            const auto shareOf = [&](std::size_t each) { return each < faster.size() ? faster[each].share : 0.0f; };
            float slowest = runs - shareOf(0);
            if (const auto& leadIn = stance.leadIn; leadIn.run[0] >= 0) {
                const float led = Blended(leadIn.blend, runTime);
                addRun(leadIn.run, std::clamp(1 + runTime / LeadInSeconds(clips, stance), 0.0f, 1.0f), running, slowest * (1 - led));
                slowest *= led;
            }
            addRun(stance.run, StrideAt(clips, stance.run, stance.gait, runTime), running, slowest);
            for (std::size_t each = 0; each < faster.size(); ++each) {
                const ChampionMoves::FasterRun& run = stance.fasterRuns[each];
                addRun(run.run, StrideAt(clips, run.run, run.gait, runTime), faster[each], shareOf(each) - shareOf(each + 1));
            }
        }

        namespace {
            // As AddLocomotion takes them.
            struct LegTimes {
                Standing standing;
                float run = 0;
            };

            // The legs of a stance on the ground, with each of its faster runs as far as the player is up to it.
            void AddLegs(Pose& pose, const Clips& clips, const Stance& stance, const Running& running, std::span<const TrackRecord> points, int index, float clock, const LegTimes& times) {
                constexpr std::size_t MostFasterRuns = 2;
                std::array<Running, MostFasterRuns> faster{};
                const std::size_t count = (std::min)(faster.size(), stance.fasterRuns.size());
                for (std::size_t each = 0; each < count; ++each)
                    faster[each] = RunningAt(points, index, clock, stance.fasterRuns[each].gait);
                AddLocomotion(pose, clips, stance, running, times.standing, times.run, 1, std::span(faster).first(count));
            }
        } // namespace

        namespace {
            // Which way the pawn itself faces, as its points have it. It doesn't turn with the player's view while it charges
            // (CHARGE_NoTurn, as Vatu's dash), and faces them again once that is over.
            float PawnYaw(std::span<const TrackRecord> points, int index, float time) {
                const int last = static_cast<int>(points.size()) - 1;
                while (index > 0 && points[index].at > time)
                    --index;
                while (index < last && points[index + 1].at <= time)
                    ++index;
                const bool chargeEnds = Charging(points[index]) && index < last && !Charging(points[index + 1]);
                return chargeEnds ? static_cast<float>(points[index].yaw) : SpotAt(points, index, time).yaw;
            }

            // Each direction's part in what a direction node shows, that of standing still last. Settled as the node comes into
            // the tree at `from`, they ease toward where the pawn goes from where it faces.
            using DirectionParts = std::array<float, ChampionMoves::RunDirections + 1>;

            DirectionParts DirectionPartsAt(std::span<const TrackRecord> points, int index, float from, float clock, float turnRate) {
                constexpr float Step = 0.03f;
                // By then nothing is left of where they went before.
                constexpr float LookBack = 1;
                from = (std::max)(from, clock - LookBack);
                DirectionParts parts{};
                for (float at = from; at == from || at < clock; at += Step) {
                    const float seconds = std::clamp(clock - at, 0.0f, Step), middle = at + seconds / 2;
                    const float kept = at == from ? 0 : std::exp(-turnRate * seconds);
                    for (float& part : parts)
                        part *= kept;

                    const Motion motion = MotionFrom(SpotAt(points, index, middle - Step), SpotAt(points, index, middle + Step), PawnYaw(points, index, middle));
                    if (motion.speed < StillSpeed) {
                        parts.back() += 1 - kept;
                        continue;
                    }
                    const auto [one, other, toOther] = RunsToward(motion.direction);
                    parts[static_cast<std::size_t>(one)] += (1 - kept) * (1 - toOther);
                    parts[static_cast<std::size_t>(other)] += (1 - kept) * toOther;
                }
                return parts;
            }

            // Calls add with a layer for each clip of a chain's play that its slot picks by which way the player goes, blended
            // by these parts.
            template<typename Add>
            void EachToward(const ChampionMoves::AbilityClips& chain, const ChainClip& play, DirectionParts parts, const Add& add) {
                const auto clipOf = [&](std::size_t place) {
                    const int clip = place < chain.startToward.size() ? chain.startToward[place] : chain.startStanding;
                    return clip >= 0 ? clip : play.clip;
                };
                // Whole poses go over one another, each by its share of what it and those under it have together.
                float under = 1 - play.weight;
                for (std::size_t place = 0; place < parts.size(); ++place) {
                    for (std::size_t other = place + 1; other < parts.size(); ++other)
                        if (clipOf(other) == clipOf(place)) parts[place] += std::exchange(parts[other], 0.0f);
                    const float part = play.weight * parts[place];
                    if (part < FaintestLayer) continue;
                    under += part;
                    add(PoseLayer{clipOf(place), play.time, part / under});
                }
            }

            // How far the tree's booster node has blended to its flying child. The node has that child up while the booster
            // was on for at least half of the stretch it looks back over (m_fBoosterTriggerPercent, 0.5 in the class's
            // defaults), on being from its device's start to its stop (TgDeviceForm_Booster tells the node of both), and it
            // turns to the child or back at the blend's own pace: the share is how much of the blend's length before the
            // moment the child was up. A recording without the device's events shows no booster.
            float BoosterShare(const ChampionMoves::TreePlays& tree, const Doings& doings, float clock) {
                constexpr std::size_t Steps = 4;
                constexpr float TriggerShare = 0.5f;
                // The booster's fuel is spent long before.
                constexpr float LongestUse = 10;
                if (tree.flying.idle < 0 || tree.flyingWindow <= 0 || tree.flyingEquip == 0 || doings.slot == NoStreamPlayer) return 0;
                std::array<float, Steps> on{};
                const auto count = [&](float from, float to) {
                    for (std::size_t step = 0; step < Steps; ++step) {
                        const float until = clock - tree.flyingBlend * static_cast<float>(step) / Steps;
                        on[step] += (std::max)(0.0f, (std::min)(to, until) - (std::max)(from, until - tree.flyingWindow));
                    }
                };

                std::optional<float> started;
                for (const FlashRecord& event : Window(doings.flash, clock - tree.flyingBlend - tree.flyingWindow - LongestUse, clock)) {
                    if (event.player != doings.slot || event.slot != tree.flyingEquip) continue;
                    const auto code = static_cast<EventCode>(event.code);
                    if (code == EventCode::Start && !started) {
                        started = event.at;
                    } else if ((code == EventCode::Stop || code == EventCode::Interrupt) && started) {
                        count(*started, event.at);
                        started.reset();
                    }
                }
                if (started) count(*started, clock);
                return static_cast<float>(std::ranges::count_if(on, [&](float seconds) { return seconds >= tree.flyingWindow * TriggerShare; })) / Steps;
            }

            // A stance of loops the tree picks by speed alone, each whole at its own (AnimNodeBlendBySpeed, which takes
            // the pawn's whole velocity): Imani's dragon.
            void AddBySpeed(Pose& pose, const Clips& clips, std::span<const std::pair<float, int>> bySpeed, const Motion& motion, float clock) {
                const float speed = std::hypot(motion.speed, motion.climb);
                std::size_t faster = 1;
                while (faster + 1 < bySpeed.size() && speed >= bySpeed[faster].first)
                    ++faster;
                const auto& [slow, slowClip] = bySpeed[faster - 1];
                const auto& [fast, fastClip] = bySpeed[faster];
                const float share = fast > slow ? std::clamp((speed - slow) / (fast - slow), 0.0f, 1.0f) : 1.0f;
                if (share < 1) AddLooped(pose, clips, slowClip, clock);
                if (share > 0) AddLooped(pose, clips, fastClip, clock, share);
            }

        } // namespace

        namespace {
            // The game's, in units a second.
            constexpr float Gravity = 1500;
            constexpr float JumpSpeed = 425;

            // Seconds until what is `height` over the ground, moving away from it at `away`, comes down on it.
            float UntilGround(float height, float away) {
                return (std::max)(0.0f, (away + std::sqrt((std::max)(away * away + 2 * Gravity * height, 0.0f))) / Gravity);
            }

            // When a dash ended between its last point and the next: how much of the way there was at its pace, the rest being at
            // the pace after it.
            float DashEnd(std::span<const TrackRecord> points, int next) {
                const auto secondsTo = [&](int at) { return points[at].at - points[at - 1].at; };
                float gone = 0, whole = 0;
                for (const auto axis : {&TrackRecord::x, &TrackRecord::y, &TrackRecord::z}) {
                    const auto paceTo = [&](int at) { return (points[at].*axis - points[at - 1].*axis) / secondsTo(at); };
                    const float after = paceTo(next + 1), lost = paceTo(next - 1) - after;
                    gone += (paceTo(next) - after) * lost;
                    whole += lost * lost;
                }
                const float share = whole > 0 ? std::clamp(gone / whole, 0.0f, 1.0f) : 1.0f;
                return points[next].at - (1 - share) * secondsTo(next);
            }

            // The jump of a player's own that a rise is.
            enum class OwnJump {
                None,
                OffGround,
                InAir
            };

            OwnJump JumpAt(const FallEvents& events, float from, float speed) {
                // The effects of a jump come with an event up to this much before or after the points have it begin.
                constexpr float Before = 0.07f, After = 0.2f;
                constexpr std::uint8_t GroundEffects = 6, AirEffects = 7;
                // Without events, as for mounts, the speed tells. Jumps off steps and slopes, and a mount's, seem that much faster
                // or slower.
                constexpr float Spread = 125;
                if (events.flash.empty()) return std::abs(speed - JumpSpeed) < Spread ? OwnJump::OffGround : OwnJump::None;
                for (const FlashRecord& event : Window(events.flash, from - Before, from + After)) {
                    if (event.player != events.player || static_cast<EventCode>(event.code) != EventCode::SpecialEffect) continue;
                    if (event.slot == GroundEffects) return OwnJump::OffGround;
                    if (event.slot == AirEffects) return OwnJump::InAir;
                }
                return OwnJump::None;
            }

            // The fall a point is in. Its points only tell between which two of them it began and ended: when follows from how
            // they fly there.
            FallSpan FallAround(std::span<const TrackRecord> points, int index, float sinksBelow, const FallEvents& events) {
                // Between the 0 of stepping off an edge and the 255 of the slowest jump.
                constexpr float LeastLaunch = 100;
                // A climb this much over what gravity leaves of the one before is a jump in the air or a push.
                constexpr float LeastPush = 300;
                // How long players mostly stand between two jumps, of the times no point caught them at it.
                constexpr float BetweenJumps = 0.05f;
                const int count = static_cast<int>(points.size());
                const auto secondsTo = [&](int at) { return points[at].at - points[at - 1].at; };
                const auto climbTo = [&](int at) { return (points[at].z - points[at - 1].z) / secondsTo(at); };
                const auto joined = [&](int at) { return at > 0 && at < count && secondsTo(at) > 0 && secondsTo(at) <= LongestTrackGap; };
                const auto slopeTo = [&](int at) { return joined(at) && !Falling(points[at]) && !Falling(points[at - 1]) ? climbTo(at) : 0.0f; };
                int first = index, last = index;
                while (joined(first) && Falling(points[first - 1]))
                    --first;
                while (joined(last + 1) && Falling(points[last + 1]))
                    ++last;

                FallSpan fall{points[first].at};
                float climb = last > first ? climbTo(first + 1) + Gravity * secondsTo(first + 1) / 2 : 0;
                const bool dashed = joined(first) && Charging(points[first - 1]);
                if (dashed) {
                    if (joined(first - 1) && Charging(points[first - 2]) && joined(first + 1)) fall.start = DashEnd(points, first);
                    if (last == first) climb = 0;
                } else if (joined(first)) {
                    const float slope = slopeTo(first - 1);
                    const float height = points[first].z - points[first - 1].z - slope * secondsTo(first);
                    // One point alone tells no speed: over the ground it is a jump's, under it a drop's.
                    if (last == first) climb = height > 0 ? std::sqrt((std::max)(JumpSpeed * JumpSpeed - 2 * Gravity * height, 0.0f)) : -std::sqrt(-2 * Gravity * height);
                    fall.start -= (std::min)(UntilGround(height, slope - climb), secondsTo(first));
                }

                // The climb from one middle between two points to the next.
                float from = fall.start;
                float climbed = climb + Gravity * (points[first].at - fall.start);
                bool rising = climbed > LeastLaunch;
                if (dashed) {
                    // A device leaves anything from all to nothing of its dash's speed (m_fPostChargeVelocityMult), and some
                    // float down after it, so only one who is seen climbing on still rises.
                    climbed = last > first ? climbTo(first + 1) : 0;
                    if (last > first) from = points[first + 1].at - secondsTo(first + 1) / 2;
                    rising = climbed > (std::max)(sinksBelow, 0.0f);
                }
                if (rising) fall.rises[fall.riseCount++] = {.from = fall.start, .jumped = !dashed && JumpAt(events, fall.start, climbed) != OwnJump::None};
                for (int to = first + 1; to <= last; ++to) {
                    const float middle = points[to].at - secondsTo(to) / 2, climbing = climbTo(to);
                    const float left = climbed - Gravity * (middle - from);
                    float leaves = climbing;
                    // As it goes on from here. One who only brushes a step or a ledge while falling sinks on after it.
                    const float whole = to < last ? climbTo(to + 1) + Gravity * (secondsTo(to + 1) + secondsTo(to)) / 2 : climbing;
                    if ((std::min)(climbing, whole) > sinksBelow && climbing - left > LeastPush && fall.riseCount < FallSpan::MostRises) {
                        // The more of it this stretch shows, the earlier in it the push came.
                        const float share = whole > climbing ? (climbing - left) / (whole - left) : 1.0f;
                        FallSpan::Rise rise{points[to].at - share * secondsTo(to)};
                        const float gained = Gravity * (middle - rise.from);
                        // One stretch alone tells no speed.
                        const OwnJump jump = JumpAt(events, rise.from, to < last ? whole + gained : 0);
                        rise.jumped = jump != OwnJump::None;
                        // One who sinks and then jumps off the ground came down in between.
                        if (jump == OwnJump::OffGround && left + gained < 0) {
                            rise.landing = -(left + gained);
                            rise.landed = rise.from - BetweenJumps / 2;
                            rise.from += BetweenJumps / 2;
                        }
                        fall.rises[fall.riseCount++] = rise;
                        rising = true;
                        // Not its own climb, a part of which was before the push: the next stretch would seem another one.
                        leaves = whole;
                    } else if (rising && climbing <= sinksBelow) {
                        fall.rises[fall.riseCount - 1].until = from + (climbed - sinksBelow) / (climbed - climbing) * (middle - from);
                        rising = false;
                    }
                    from = middle;
                    climbed = leaves;
                }

                if (joined(last + 1)) {
                    const float slope = slopeTo(last + 2);
                    if (last > first) climb = climbTo(last) - Gravity * secondsTo(last) / 2;
                    fall.end = points[last].at + (std::min)(UntilGround(points[last].z - points[last + 1].z + slope * secondsTo(last + 1), climb - slope), secondsTo(last + 1));
                    fall.landing = Gravity * (fall.end - points[last].at) - climb;
                    const int on = joined(last + 2) ? last + 2 : last + 1;
                    fall.movesOn = std::hypot(points[on].x - points[on - 1].x, points[on].y - points[on - 1].y) > StillSpeed * secondsTo(on);
                } else if (last + 1 < count) {
                    fall.end = points[last + 1].at;
                }
                if (const float sinks = from + (climbed - sinksBelow) / Gravity; rising && sinks < fall.end) fall.rises[fall.riseCount - 1].until = sinks;
                return fall;
            }

            // When the dash up to the point before this one ended, for one that halted the player on the ground.
            std::optional<float> HaltedAt(std::span<const TrackRecord> points, int at, const FallEvents& events) {
                // The device's events come up to about this much before or after what the points say of it.
                constexpr float Around = 0.3f;
                const auto joined = [&](int each) { return each > 0 && each < static_cast<int>(points.size()) && points[each].at > points[each - 1].at && points[each].at - points[each - 1].at <= LongestTrackGap; };
                if (!events.haltingDashes || !joined(at) || !Charging(points[at - 1]) || Charging(points[at]) || Falling(points[at])) return std::nullopt;
                const bool halts = std::ranges::any_of(Window(events.flash, points[at - 1].at - Around, points[at].at + Around), [&](const FlashRecord& event) { return event.player == events.player && event.slot < 32 && (events.haltingDashes >> event.slot & 1) != 0; });
                if (!halts) return std::nullopt;
                if (!joined(at - 1) || !Charging(points[at - 2]) || !joined(at + 1)) return (points[at - 1].at + points[at].at) / 2;
                return DashEnd(points, at);
            }
        } // namespace

        Falls FallsUntil(std::span<const TrackRecord> points, int index, float clock, float sinksBelow, const FallEvents& events) {
            // The landing's clip has played and given way to standing by then.
            constexpr float Shows = 2;
            // Until the arms come down after a nether step on the ground in gameplay videos.
            constexpr float HaltedFall = 0.03f;
            Falls falls;
            // The point ahead tells of a jump that began since the one the player is at.
            int at = index + 1 < static_cast<int>(points.size()) && points[index + 1].at - points[index].at <= LongestTrackGap ? index + 1 : index;
            while (at >= 0 && falls.count < Falls::Most && clock - points[at].at < Shows) {
                if (!Falling(points[at])) {
                    if (const auto halted = HaltedAt(points, at, events); halted && *halted <= clock) falls.spans[falls.count++] = {*halted, *halted + HaltedFall};
                    --at;
                    continue;
                }

                const FallSpan fall = FallAround(points, at, sinksBelow, events);
                if (fall.start <= clock) falls.spans[falls.count++] = fall;
                while (at >= 0 && points[at].at >= fall.start)
                    --at;
            }
            std::reverse(falls.spans.begin(), falls.spans.begin() + static_cast<std::ptrdiff_t>(falls.count));
            return falls;
        }

        Glide GlideAt(std::span<const TrackRecord> points, const Falls& falls, float clock, float blend, float shownSince) {
            // The glide's share of gravity and its fastest fall (TgPawn_Androxus's m_fAirHangGravityModifier and
            // m_fJumpHoldMaxFallSpeed).
            constexpr float GlideGravity = 0.2f * Gravity, FastestGlide = 185;
            // Between the nether steps of a chain he hangs in the air this long either way.
            constexpr float StepHangs = 0.3f;
            // About what the points leave open.
            constexpr float Unsure = 0.06f;
            constexpr std::size_t Standing = 0, Gliding = 1;
            BlendList<2> node(Standing);
            Glide glide;
            const auto turnTo = [&](std::size_t child, float at) {
                if (at <= clock) node.Switch(child, at, at < shownSince ? 0 : blend);
            };
            const auto add = [&](float began, float ended) {
                if (began <= clock) glide.began = began;
                turnTo(Gliding, began);
                turnTo(Standing, ended);
            };

            for (const FallSpan& fall : falls.All()) {
                const auto first = static_cast<std::size_t>(std::ranges::lower_bound(points, fall.start, {}, &TrackRecord::at) - points.begin());
                const bool stepped = first > 0 && first < points.size() && Charging(points[first - 1]) && Falling(points[first]);
                std::optional<float> began;
                bool told = false;
                float from = fall.start;
                // Two stretches between points tell how much of the time between their middles he glided.
                for (std::size_t at = first + 1; at + 1 < points.size() && Falling(points[at + 1]) && points[at + 1].at < fall.end; ++at) {
                    const float before = points[at].at - points[at - 1].at, after = points[at + 1].at - points[at].at;
                    const float climb = (points[at + 1].z - points[at].z) / after;
                    const float lost = (points[at].z - points[at - 1].z) / before - climb;
                    const float until = points[at].at + after / 2;
                    // Some heights are whole units.
                    const bool slow = climb <= 0 && climb >= -FastestGlide - 1 / after;
                    const float glided = slow ? std::clamp((Gravity - lost / ((before + after) / 2)) / (Gravity - GlideGravity), 0.0f, 1.0f) : 0.0f;
                    if (glided >= 0.5f && !began) {
                        began = until - glided * (until - from);
                    } else if (glided < 0.5f && began) {
                        const float ended = from + glided * (until - from);
                        const bool hung = stepped && *began - fall.start < Unsure && std::abs(ended - fall.start - StepHangs) < Unsure;
                        if (!hung) add(*began, ended);
                        began.reset();
                    }
                    told = true;
                    from = until;
                }

                // Of the players whose points tell, nine in ten glide after a step.
                if (stepped && !told) began = fall.start;
                if (began) add(*began, fall.end);
            }
            node.AdvanceTo(clock);
            glide.share = node.Weight(Gliding);
            return glide;
        }

        float ClimbStart(std::span<const TrackRecord> points, int index) {
            int first = index;
            while (first > 0 && Climbing(points[first - 1]) && points[first].at - points[first - 1].at <= LongestTrackGap)
                --first;
            return points[first].at;
        }

        namespace {
            using ChampionMoves::FallState;

            int ClipOf(const FallNode& node, FallState state) {
                switch (state) {
                    case FallState::TakeOff:
                        return node.takeOff;
                    case FallState::Rise:
                        return node.rise;
                    case FallState::Apex:
                        return node.apex;
                    case FallState::Fall:
                        return node.fall;
                    case FallState::Land:
                        return node.land;
                    default:
                        return -1;
                }
            }

            // A child a fall node turns to and when, the rate its clip plays at and whether it shows at once, without a blend.
            struct FallTurn {
                FallState state = FallState::Standing;
                float at = 0;
                float rate = 1;
                bool atOnce = false;
            };

            // Calls turnTo with each child the node turns to, up to the clock: as a rise begins its take-off and after that
            // clip its rise loop, as they sink its pre-down where it has one and its fall, and after the fall alone its
            // landing.
            template<typename TurnTo>
            void WalkFallNode(const Clips& clips, const FallNode& node, const Falls& falls, float clock, const TurnTo& turnTo) {
                // The points may have a leap's push this much after the event that began its slot.
                constexpr float LeapSpread = 0.1f;
                FallTurn shown;
                const auto enter = [&](FallState next, float at, bool atOnce = false, bool moving = false) {
                    // A push the points only half show can seem over before it began.
                    at = (std::max)(at, shown.at);
                    if (at > clock) return;
                    shown = {next, at, node.blends.RateOf(next, moving), atOnce};
                    if (next == FallState::Standing || ClipOf(node, next) >= 0) turnTo(shown);
                };
                // As the state's clip ends, unless something else comes first.
                const auto follow = [&](FallState next, float before) {
                    const float ends = shown.at + SecondsOf(clips, ClipOf(node, shown.state)) / shown.rate;
                    if (ends < before) enter(next, ends);
                };
                const auto comeDown = [&](float at, bool moving) { enter(shown.state == FallState::Fall && node.land >= 0 ? FallState::Land : FallState::Standing, at, false, moving); };
                const auto standUp = [&](float before) {
                    if (shown.state == FallState::Land && !node.staysLanded) follow(FallState::Standing, before);
                };

                for (const FallSpan& fall : falls.All()) {
                    const bool climbs = node.rise >= 0 || node.takeOff >= 0;
                    const auto rises = std::span(fall.rises).first(climbs ? fall.riseCount : 0);
                    if (fall.end <= node.shownSince || (node.jumpsOnly && std::ranges::none_of(rises, &FallSpan::Rise::jumped))) continue;
                    standUp(fall.start);
                    const bool within = fall.start < node.shownSince;
                    if (within || rises.empty() || rises.front().from > fall.start) enter(FallState::Fall, (std::max)(fall.start, node.shownSince), within);
                    for (std::size_t rise = 0; rise < rises.size(); ++rise) {
                        const auto [from, until, landed, landing, jumped] = rises[rise];
                        const float next = rise + 1 < rises.size() ? (std::min)(rises[rise + 1].from, rises[rise + 1].landed) : fall.end;
                        if (next <= node.shownSince) continue;
                        const bool entered = from < node.shownSince;
                        if (landed < from && landed > node.shownSince) comeDown(landed, fall.movesOn);
                        // One pushed up in the air goes on rising or falling as before: only a jump of their own begins a rise there,
                        // or the push of the leap whose slot the node is in.
                        const bool inAir = shown.state != FallState::Standing && shown.state != FallState::Land;
                        const bool leaps = node.risesOnEntry && from < node.shownSince + LeapSpread;
                        const bool begins = entered ? (node.risesOnEntry || jumped) && node.shownSince < until : jumped || leaps || !inAir;
                        if (begins) enter(node.takeOff >= 0 ? FallState::TakeOff : FallState::Rise, (std::max)(from, node.shownSince), entered);
                        if (shown.state == FallState::TakeOff) follow(FallState::Rise, (std::min)(until, next));
                        if (shown.state == FallState::TakeOff || shown.state == FallState::Rise) enter(node.apex >= 0 ? FallState::Apex : FallState::Fall, until);
                        if (shown.state == FallState::Apex) follow(FallState::Fall, next);
                    }
                    comeDown(fall.end, fall.movesOn);
                }
                standUp(FLT_MAX);
            }

            // When the standing or the run going on came into the tree, where what its chain plays first starts over: as the
            // player took it up after the other for long enough that it had faded out, landed or left another posture. None for
            // longer ago than is looked.
            std::optional<float> CameIn(const Clips& clips, const FallNode& falls, const ChampionMoves::Gait& gait, std::span<const TrackRecord> points, int index, float clock, bool running) {
                const auto joined = [&](int at) { return at > 0 && at < static_cast<int>(points.size()) && points[at].at > points[at - 1].at && points[at].at - points[at - 1].at <= LongestTrackGap; };
                const float fade = running ? gait.toStand : gait.toRun;
                int at = joined(index + 1) ? index + 1 : index;
                // Up in the air it is the one from before.
                while (Falling(points[at]) && joined(at))
                    --at;
                float began = clock, other = 0;
                for (; clock - points[at].at < LongestLook; --at) {
                    if (!joined(at) || RecordedPosture(points[at]) != RecordedPosture(points[at - 1])) return began;
                    if (Falling(points[at - 1])) {
                        const FallSpan fall = FallAround(points, at - 1, 0, {});
                        float landed = fall.end;
                        WalkFallNode(clips, falls, Falls{{fall}, 1}, FLT_MAX, [&landed](const FallTurn& turn) {
                            if (turn.state == FallState::Standing) landed = turn.at;
                        });
                        // Off a step they are down again before it has faded out.
                        const FallState first = fall.riseCount > 0 ? FallState::TakeOff : FallState::Fall;
                        if (landed - fall.start >= falls.blends.Between(FallState::Standing, first)) return (std::max)(began, landed);
                        while (Falling(points[at - 1]) && joined(at - 1))
                            --at;
                    }

                    const TrackRecord &from = points[at - 1], &to = points[at];
                    const float dx = to.x - from.x, dy = to.y - from.y, still = gait.above * (to.at - from.at);
                    const bool ran = dx * dx + dy * dy > still * still;
                    if (ran == running) {
                        began = from.at;
                        other = 0;
                        continue;
                    }
                    other += (std::min)(to.at, clock) - from.at;
                    if (other >= fade) return began;
                }
                return std::nullopt;
            }

            // A player's body, how they went and what they did, by a clock that is `lead` ahead of that of their points.
            struct Walker {
                const Clips& clips;
                const Moves& moves;
                std::span<const TrackRecord> points;
                const Doings& doings;
                float lead = 0;
            };

            // How long the body or the hands show what an event of the player's starts or ends. None for one they don't show.
            std::optional<float> ShownFor(const Clips& clips, const auto& moves, const Stance& stance, const FlashRecord& event) {
                const auto secondsOf = [&](int clip) { return clip < 0 ? 0.0f : SecondsOf(clips, clip); };
                if (Is(event, EventCode::Reload)) return event.value > 0 ? event.value : secondsOf(stance.reload);
                if (Is(event, EventCode::PawnGeneric1) || Is(event, EventCode::PawnGeneric2)) {
                    const auto played = std::ranges::find(moves.deviceSlots, event.code, &ChampionMoves::DeviceSlot::pawnEvent);
                    return played == moves.deviceSlots.end() ? std::nullopt : std::optional(secondsOf(played->chain.start));
                }
                const bool starts = Is(event, EventCode::Start) || IsFire(event);
                if (!starts && !Is(event, EventCode::Stop) && !Is(event, EventCode::Interrupt)) return std::nullopt;
                if (event.slot == WeaponSlot) return starts ? secondsOf(stance.fire[0]) : 0;

                const auto shownOf = [&](const ChampionMoves::AbilityClips& chain) { return chain.Any() ? std::optional(secondsOf(starts ? chain.start : chain.end)) : std::nullopt; };
                const auto& equips = ChampionMoves::AbilityEquipSlotOf;
                if (const auto ability = std::ranges::find(equips, event.slot); ability != equips.end()) return shownOf(moves.abilities[static_cast<std::size_t>(ability - equips.begin())]);
                if (event.slot == ChampionMoves::SupportEquipSlot) return shownOf(moves.support);
                const auto own = std::ranges::find(moves.deviceSlots, event.slot, &ChampionMoves::DeviceSlot::equip);
                return own == moves.deviceSlots.end() ? std::nullopt : shownOf(own->chain);
            }

            // Since when what a player stands or runs in has been in the tree, not before `since`. What they do on the spot takes
            // the standing out of it, but not the legs' run.
            float InTreeSince(const Walker& walker, const Stance& stance, int index, float clock, bool running, float since) {
                const auto began = CameIn(walker.clips, FallNode(stance, walker.moves.fallBlends), stance.gait, walker.points, index, clock, running);
                if (began) since = (std::max)(since, *began);
                if (running) return since;
                return (std::max)(since, DoneBy(walker.clips, walker.moves, stance, walker.doings, (std::max)(since, clock - LongestLook) + walker.lead, clock + walker.lead) - walker.lead);
            }

            // One of the choices by its chance, other than the one before (AnimNodeRandom).
            std::size_t NextBreak(const ChampionMoves::IdleBreaks& breaks, std::size_t before, Playback::Random& random) {
                const auto chanceOf = [&](std::size_t choice) { return choice == before ? 0.0f : breaks.choices[choice].chance; };
                float drawn = 0;
                for (std::size_t choice = 0; choice < breaks.choices.size(); ++choice)
                    drawn += chanceOf(choice);
                drawn *= random.Unit();

                std::size_t next = before;
                for (std::size_t choice = 0; choice < breaks.choices.size() && drawn >= 0; ++choice) {
                    if (chanceOf(choice) <= 0) continue;
                    next = choice;
                    drawn -= chanceOf(choice);
                }
                return next;
            }

            // The break of the idle that the moves recorded since it came in have it in, or the one it came out of last, with the
            // idle begun anew. `ofTree` tells those of the tree it is in.
            Standing AsRecorded(const Clips& clips, const ChampionMoves::IdleBreaks& breaks, const Standing& idle, std::span<const IdleMoveRecord> moves, const auto& ofTree, float clock) {
                const auto last = std::find_if(moves.rbegin(), moves.rend(), ofTree);
                const bool over = last != moves.rend() && last->move == IdleMoveRecord::None;
                const auto began = over ? std::find_if(std::next(last), moves.rend(), ofTree) : last;
                if (began == moves.rend()) return idle;
                const auto choice = std::ranges::find(breaks.choices, int{began->move}, &ChampionMoves::IdleBreaks::Choice::child);
                if (choice == breaks.choices.end()) return over ? Standing{clock - last->at} : idle;

                const float seconds = SecondsOf(clips, choice->clip), into = clock - began->at;
                const bool goesOn = into >= seconds && choice->loop >= 0;
                const float time = goesOn ? Looped(SecondsOf(clips, choice->loop), into - seconds) : (std::min)(into, seconds);
                // The game may not move the tree of a pawn out of sight, so a break can be on record for longer than it lasts.
                const float out = over ? last->at : choice->loop < 0 ? began->at + seconds : FLT_MAX;
                const bool leaves = clock >= out;
                return {leaves ? clock - out : idle.idle, goesOn ? choice->loop : choice->clip, time, leaves ? 1 - Blended(breaks.blendOut, clock - out) : Blended(breaks.blendIn, into)};
            }

            // `usual` is the time of what plays all along, and nothing came into the tree before `since`.
            LegTimes LegTimesAt(const Walker& walker, const Stance& stance, int index, float clock, float usual, float since = -FLT_MAX) {
                LegTimes times{{usual}, usual};
                const bool standsAnew = !stance.settling.clips.empty() || (!stance.breaks.choices.empty() && HasEvents(walker.doings));
                if (const float stood = standsAnew ? InTreeSince(walker, stance, index, clock, false, since) : -FLT_MAX; stood > -FLT_MAX) times.standing = StandingSince(walker.clips, stance, walker.doings, false, stood, clock);

                const float ran = stance.leadIn.run[0] < 0 ? -FLT_MAX : InTreeSince(walker, stance, index, clock, true, since);
                if (ran == -FLT_MAX) return times;
                if (stance.leadIn.rested > 0) {
                    while (index > 0 && walker.points[index].at > ran)
                        --index;
                    if (ran - InTreeSince(walker, stance, index, ran, false, since) < stance.leadIn.rested) return times;
                }
                times.run = clock - ran - LeadInSeconds(walker.clips, stance);
                return times;
            }

            // How far the tree has gone over to the stance for out of combat and since when the player was, -FLT_MAX for as long
            // as their pawn has lived.
            struct CalmShown {
                float share = 0, since = -FLT_MAX;
            };

            CalmShown CalmAt(const ChampionMoves::Calm& calm, std::span<const PlayerStateRecord> states, float clock) {
                const auto inCombat = [](const PlayerStateRecord& state) { return (state.flags & StateInCombat) != 0; };
                const auto after = std::ranges::upper_bound(states, clock, {}, &PlayerStateRecord::at);
                if (calm.stance.idle < 0 || after == states.begin()) return {};
                const float blend = (std::max)(calm.blend, 0.001f);
                auto at = after - 1;
                while (at != states.begin() && clock - at->at < blend)
                    --at;
                CalmShown shown{inCombat(*at) ? 0.0f : 1.0f};
                for (; at != after; ++at) {
                    const float seconds = (at + 1 == after ? clock : at[1].at) - at->at;
                    shown.share = std::clamp(shown.share + (inCombat(*at) ? -seconds : seconds) / blend, 0.0f, 1.0f);
                }
                if (shown.share <= 0) return shown;

                at = after - 1;
                while (at != states.begin() && inCombat(*at))
                    --at;
                while (at != states.begin() && !inCombat(at[-1]))
                    --at;
                // A pawn that died in combat stays behind.
                if (at != states.begin() && !(at[-1].flags & StateDead)) shown.since = at->at;
                return shown;
            }

            LegTimes CalmTimesAt(const Walker& walker, const CalmShown& shown, int index, float clock, float usual) {
                const Stance& stance = walker.moves.calm.stance;
                if (!walker.moves.calm.settlesOnce) return LegTimesAt(walker, stance, index, clock, usual, shown.since);
                LegTimes times{{usual}, shown.since == -FLT_MAX ? usual : clock - shown.since - LeadInSeconds(walker.clips, stance)};
                const float stood = InTreeSince(walker, stance, index, clock, false, shown.since);
                if (stood > -FLT_MAX) times.standing = StandingSince(walker.clips, stance, walker.doings, false, (std::max)(shown.since, stood - SettlingSeconds(walker.clips, stance)), clock);
                return times;
            }
        } // namespace

        template<typename AnyMoves>
        float DoneBy(const Clips& clips, const AnyMoves& moves, const Stance& stance, const Doings& doings, float from, float clock) {
            // By then what they do has covered what stood before.
            constexpr float Covered = 0.3f;
            // Longer than the clips a use begins with.
            constexpr float LongestClip = 4;
            float newest = -FLT_MAX, done = -FLT_MAX;
            const auto events = Window(doings.flash, from, clock - Covered);
            for (auto event = events.rbegin(); event != events.rend() && newest - event->at <= LongestClip; ++event) {
                const auto shown = event->player == doings.slot ? ShownFor(clips, moves, stance, *event) : std::nullopt;
                if (!shown) continue;
                newest = (std::max)(newest, event->at);
                done = (std::max)(done, event->at + *shown);
            }
            return done;
        }

        template float DoneBy(const Clips&, const ChampionMoves::HandMoves&, const Stance&, const Doings&, float, float);

        Standing StandingSince(const Clips& clips, const Stance& stance, const Doings& doings, bool firstPerson, float since, float clock) {
            Standing standing{clock - since - SettlingSeconds(clips, stance)};
            const ChampionMoves::IdleBreaks& breaks = stance.breaks;
            const float round = SecondsOf(clips, stance.idle) / stance.idleRate;
            if (breaks.choices.empty() || round <= 0) return standing;
            // Only the recording player's hands are on record, and those from their first moment.
            const auto ofTree = [firstPerson](const IdleMoveRecord& move) { return (move.firstPerson != 0) == firstPerson; };
            if (std::ranges::any_of(doings.idleMoves, ofTree)) return AsRecorded(clips, breaks, standing, Window(doings.idleMoves, since, clock), ofTree, clock);

            Playback::Random random((std::uint64_t{doings.slot} << 32) ^ std::bit_cast<std::uint32_t>(since));
            const float drawn = breaks.soonest + (breaks.latest - breaks.soonest) * random.Unit();
            // How long the idle goes on before the next break.
            const auto idlesFor = [&] {
                if (breaks.eachRound <= 0) return breaks.endsRound ? round * (std::max)(1.0f, std::ceil(drawn / round)) : drawn;
                float seconds = round;
                while (seconds <= standing.idle && random.Unit() > breaks.eachRound)
                    seconds += round;
                return seconds;
            };
            auto choice = static_cast<std::size_t>(random.Below(static_cast<int>(breaks.choices.size())));
            for (float idles = idlesFor(); standing.idle >= idles; idles = idlesFor()) {
                choice = NextBreak(breaks, choice, random);
                const auto& [clip, loop, chance, child] = breaks.choices[choice];
                const float seconds = SecondsOf(clips, clip), into = standing.idle - idles;
                if (into >= seconds && loop < 0) {
                    standing = {into - seconds, clip, into, 1 - Blended(breaks.blendOut, into - seconds)};
                    continue;
                }

                const bool goesOn = into >= seconds;
                return {standing.idle, goesOn ? loop : clip, goesOn ? Looped(SecondsOf(clips, loop), into - seconds) : into, Blended(breaks.blendIn, into)};
            }
            return standing;
        }

        void AddAbility(Pose& pose, const ChainClip& play, const ChampionMoves::AbilityClips* chain, std::span<const TrackRecord> points, int index, float from, float clock) {
            if (!chain || !chain->GoesByDirection(play.clip)) {
                play.AddTo(pose);
                return;
            }

            EachToward(*chain, play, DirectionPartsAt(points, index, from, clock, chain->startTurnRate), [&](const PoseLayer& layer) { pose.Add(layer); });
        }

        float OnGroundSince(const Clips& clips, const FallNode& node, std::span<const TrackRecord> points, int index, float clock) {
            for (int at = index; at >= 0 && points[at].at > node.shownSince; --at) {
                if (!Falling(points[at])) continue;
                std::optional<float> since;
                WalkFallNode(clips, node, Falls{{FallAround(points, at, 0, {})}, 1}, clock, [&since](const FallTurn& turn) {
                    if (turn.state == FallState::Standing) since = turn.at;
                });
                if (since) return *since;
                while (at > 0 && Falling(points[at - 1]))
                    --at;
            }
            return node.shownSince;
        }

        float HoldTime(const Clips& clips, const ChampionMoves::AbilityClips& chain, const ChainClip& hold, float shownSince, std::span<const TrackRecord> points, int index, float clock) {
            if (!chain.fallBlends.groundAnew) return hold.time;
            const float since = OnGroundSince(clips, FallNode(chain, shownSince), points, index, clock);
            return since > shownSince ? Looped(SecondsOf(clips, hold.clip), clock - since) : hold.time;
        }

        float AddAir(Pose& pose, const Clips& clips, const FallNode& node, const Falls& falls, float clock, float weight, int standing) {
            if (weight < FaintestLayer || falls.count == 0) return 0;
            constexpr std::size_t States = ChampionMoves::FallBlends::States;
            const auto placeOf = [](FallState state) { return static_cast<std::size_t>(state); };
            BlendList<States> shown(placeOf(FallState::Standing));
            std::array<FallTurn, States> turns{};
            FallState child = FallState::Standing;
            WalkFallNode(clips, node, falls, clock, [&](const FallTurn& turn) {
                shown.Switch(placeOf(turn.state), turn.at, turn.atOnce ? 0 : node.blends.Between(child, turn.state));
                turns[placeOf(turn.state)] = turn;
                child = turn.state;
            });
            shown.AdvanceTo(clock);

            // Whole poses go over one another, each by its share of what it and those under it have together.
            const float airborne = 1 - shown.Weight(placeOf(FallState::Standing));
            float under = 1 - weight * airborne;
            const float landed = turns[placeOf(FallState::Land)].at;
            for (const FallState state : {FallState::TakeOff, FallState::Rise, FallState::Apex, FallState::Fall, FallState::Land}) {
                const float part = weight * shown.Weight(placeOf(state));
                if (part < FaintestLayer) continue;
                under += part;
                const int clip = ClipOf(node, state);
                const float share = standing < 0 ? part / under : part;
                const FallTurn& turn = turns[placeOf(state)];
                // The node doesn't move its other clips on while it plays the landing.
                const float into = ((landed > turn.at ? landed : clock) - turn.at) * turn.rate;
                if (state == FallState::Rise || state == FallState::Fall)
                    AddLooped(pose, clips, clip, into, share, standing);
                else
                    pose.Add({clip, into, share, -1, standing});
            }
            return airborne;
        }

        void AddFallPlays(std::vector<ClipPlay>& plays, const Clips& clips, const FallNode& node, const Falls& falls, float clock) {
            bool inAir = false;
            WalkFallNode(clips, node, falls, clock, [&](const FallTurn& turn) {
                if (inAir) plays.back().ends = plays.back().lasts = (std::min)(plays.back().ends, turn.at);
                const int clip = ClipOf(node, turn.state);
                inAir = clip >= 0;
                if (!inAir) return;
                const float length = (std::max)(SecondsOf(clips, clip) / turn.rate, 0.01f);
                const bool loops = turn.state == FallState::Rise || turn.state == FallState::Fall;
                const float ends = loops ? FLT_MAX : turn.at + length;
                plays.push_back({clip, turn.at, turn.rate, ends, length, loops, ends, turn.at});
            });
        }

        namespace {
            struct TurnShown {
                float degrees = 0; // How far right of where the legs face the player looks.
                float share = 0;   // The node's in the tree, which its speed node fades as the player starts and stops.
                int clip = -1;
                float time = 0, weight = 0;
            };

            // The legs' turn in place at the clock, as the tree's node ticks it (TgAnimTurnInPlace::TickAnim) over the time
            // the player has stood: what they turn adds up, and past a transition's angle less the threshold that transition's
            // clip plays while the turn winds down by its angle over the clip; a turn still growing early in the clip switches
            // to a bigger transition. The speed node over it fades it out as the player runs or jumps, which drops the turn
            // once it is out of the tree.
            TurnShown TurnAt(const Clips& clips, const ChampionMoves::TurnInPlace& turn, const ChampionMoves::Gait& gait, std::span<const TrackRecord> points, int index, float clock) {
                constexpr float Step = 1.0f / 30;
                // Stood longer, the turn is taken from this long ago.
                constexpr float LongestStand = 30;
                const float fadeIn = (std::max)(gait.toStand, 0.001f), fadeOut = (std::max)(gait.toRun, 0.001f);
                const auto joined = [&](int at) { return at > 0 && points[at].at > points[at - 1].at && points[at].at - points[at - 1].at <= LongestTrackGap; };
                // Over the stretch up to a point.
                const auto standing = [&](int at) {
                    if (Falling(points[at]) || Climbing(points[at])) return false;
                    if (!joined(at)) return true;
                    return std::hypot(points[at].x - points[at - 1].x, points[at].y - points[at - 1].y) <= gait.above * (points[at].at - points[at - 1].at);
                };
                // Back to where the node was out of the tree, or as far as is looked.
                int first = index;
                bool stood = false, faded = false;
                for (float moving = 0; joined(first) && clock - points[first - 1].at < LongestStand; --first) {
                    const bool still = standing(first);
                    stood = stood || still;
                    moving = still ? 0 : moving + points[first].at - points[first - 1].at;
                    if ((faded = moving >= fadeOut)) break;
                }
                if (!stood && !standing(first)) return {};

                // An angle of up to one and a half turns to within half a turn either way: std::remainder cost more than the
                // rest of this together.
                const auto wrapped = [](float degrees) { return degrees > 180 ? degrees - 360 : degrees < -180 ? degrees + 360 : degrees; };
                // The look turns the short way between points, adding up past half a circle.
                const int last = index + 1 < static_cast<int>(points.size()) && joined(index + 1) ? index + 1 : index;
                int at = first;
                float unwrapped = points[first].yaw;
                const auto yawAt = [&](float time) {
                    while (at < last && points[at + 1].at <= time) {
                        unwrapped += wrapped(static_cast<float>(points[at + 1].yaw - points[at].yaw));
                        ++at;
                    }
                    if (at == last) return unwrapped;
                    const float share = std::clamp((time - points[at].at) / (points[at + 1].at - points[at].at), 0.0f, 1.0f);
                    return unwrapped + wrapped(static_cast<float>(points[at + 1].yaw - points[at].yaw)) * share;
                };
                const auto lengthOf = [&](int transition) { return (std::max)(SecondsOf(clips, turn.transitions[static_cast<std::size_t>(transition)].clip), 0.01f); };
                const auto angleOf = [&](int transition) { return turn.transitions[static_cast<std::size_t>(transition)].degrees; };
                // A turn short of this starts no transition.
                float least = FLT_MAX;
                for (int each = 0; each < static_cast<int>(turn.transitions.size()); ++each)
                    least = (std::min)(least, std::abs(angleOf(each)) - turn.threshold);

                TurnShown shown;
                shown.share = !faded && standing(first) ? 1.0f : 0.0f;
                int current = -1;
                bool playing = false;
                float looked = yawAt(points[first].at);
                for (float time = points[first].at; time < clock;) {
                    const bool still = standing(at < last ? at + 1 : at);
                    float step = (std::min)(Step, clock - time);
                    // Standing with nothing playing, the turn goes straight to the next point, and a stretch whose ends are
                    // both short of a transition is one step.
                    if (still && !playing && shown.weight <= 0 && shown.share >= 1) {
                        const float until = at < last ? (std::min)(points[at + 1].at, clock) : clock;
                        if (until - time > step && (std::max)(std::abs(shown.degrees), std::abs(shown.degrees + yawAt(until) - looked)) <= least) step = until - time;
                    }
                    time += step;
                    const float now = yawAt(time), turned = now - looked;
                    looked = now;
                    shown.share = std::clamp(shown.share + (still ? step / fadeIn : -step / fadeOut), 0.0f, 1.0f);
                    if (shown.share <= 0) {
                        shown = {};
                        playing = false;
                        continue;
                    }
                    shown.degrees = wrapped(shown.degrees + turned);
                    bool maySwitch = false;
                    if (playing) {
                        const float length = lengthOf(current), played = (std::min)(step, length - shown.time);
                        shown.degrees -= angleOf(current) / length * played;
                        shown.time += played;
                        playing = shown.time < length;
                        maySwitch = playing && shown.time < turn.switchShare * length;
                    }
                    if (!playing || maySwitch) {
                        // Where the turn will be once the clip playing ends, at the rate the player turns.
                        const float ahead = shown.degrees + (playing ? (lengthOf(current) - shown.time) * turned / step : 0);
                        int best = -1;
                        for (int each = 0; each < static_cast<int>(turn.transitions.size()); ++each)
                            if (shown.degrees * angleOf(each) >= 0 && std::abs(ahead) > std::abs(angleOf(each)) - turn.threshold && (best < 0 || std::abs(angleOf(each)) > std::abs(angleOf(best)))) best = each;
                        if (best >= 0 && !playing) {
                            playing = true;
                            current = best;
                            shown.time = 0;
                        } else if (best >= 0 && best != current && angleOf(current) * angleOf(best) > 0) {
                            const bool smaller = std::abs(angleOf(best)) < std::abs(angleOf(current));
                            if (!smaller || std::abs(ahead) < std::abs(angleOf(best)) + turn.threshold) current = best;
                        }
                    }
                    shown.weight = std::clamp(shown.weight + (playing ? step : -step) / (std::max)(turn.blend, 0.001f), 0.0f, 1.0f);
                }
                if (current >= 0 && shown.weight > 0) shown.clip = turn.transitions[static_cast<std::size_t>(current)].clip;
                return shown;
            }

            namespace BodyWay = ChampionModel::BodyWay;
            using ChampionMoves::BodyPlay;
            using ChampionMoves::TreeSlot;

            // How much the body goes each way. A transition steps the legs round for `turning` of its standing.
            std::array<float, BodyWay::Count> GoingOf(const Running& running, float airborne, float turning) {
                std::array<float, BodyWay::Count> going{};
                const float stands = 1 - running.share, grounded = 1 - airborne;
                going[BodyWay::Standing] = grounded * stands * (1 - turning);
                going[BodyWay::Turning] = grounded * stands * turning;
                going[BodyWay::InAir] = airborne * stands;
                for (std::size_t direction = 0; direction < BodyWay::Directions; ++direction) {
                    const float runs = running.share * running.toward[direction];
                    going[BodyWay::Running + direction] = grounded * runs;
                    going[BodyWay::InAirRunning + direction] = airborne * runs;
                }
                return going;
            }

            // Puts the clips of the device slots over what the body does on its own, each on the parts of it the tree gives it.
            class BodyPlays {
            public:
                // `stride` is how far through its cycle the run is.
                BodyPlays(Pose& pose, const Clips& clips, const Moves& moves, float stride) : pose_(pose), clips_(clips), moves_(moves), stride_(stride) {}

                // A clip of a child of some of the slot nodes, with everything else the tree plays there then.
                void Add(int child, PoseLayer layer, unsigned nodes) {
                    if (layer.clip < 0 || layer.weight < FaintestLayer) return;
                    const BodyPlay* play = PlayWith(child, layer.clip);
                    if (!play) {
                        const auto known = std::ranges::find(moves_.bodyPlays, child, &BodyPlay::child);
                        AddWhole(known == moves_.bodyPlays.end() ? nullptr : &*known, layer, nodes);
                        return;
                    }

                    const BodyPlay::On* on = PartOf(*play, nodes);
                    if (!on) return;
                    const int set = ShownIn(*play, layer.clip)->set;
                    const float played = layer.time / (std::max)(SecondsOf(clips_, layer.clip), 0.01f);
                    for (const BodyPlay::Shown& shown : on->clips) {
                        if (!Shows(shown.part)) continue;
                        const float length = SecondsOf(clips_, shown.clip);
                        PoseLayer each{shown.clip, layer.time, layer.weight, -1, -1, shown.part, layer.beside};
                        if (shown.withRun)
                            each.time = stride_ * length;
                        else if (shown.set >= 0 && shown.set == set)
                            each.time = played * length;
                        pose_.Add(each);
                        layer.beside = true;
                    }
                }

                // A clip of a direction node that was picked already, on all that the node's clips take together.
                void AddToward(int child, const PoseLayer& layer, unsigned nodes) {
                    AddWhole(PlayWith(child, layer.clip), layer, nodes);
                }

            private:
                // On all that a play takes on some of the nodes, null for a clip of none.
                void AddWhole(const BodyPlay* play, PoseLayer layer, unsigned nodes) {
                    const BodyPlay::On* on = play ? PartOf(*play, nodes) : nullptr;
                    if (play && !on) return;
                    layer.part = on ? on->whole : moves_.usualPart;
                    pose_.Add(layer);
                }

                // What a play shows on some of the nodes, null for nothing.
                static const BodyPlay::On* PartOf(const BodyPlay& play, unsigned nodes) {
                    const auto on = std::ranges::find(play.on, nodes & play.on.front().nodes, &BodyPlay::On::nodes);
                    return on == play.on.end() ? nullptr : &*on;
                }

                // Null for none. Legs may run the cycle of a clip the rest of the body plays from its start.
                static const BodyPlay::Shown* ShownIn(const BodyPlay& play, int clip) {
                    const BodyPlay::Shown* running = nullptr;
                    for (const BodyPlay::Shown& shown : play.on.front().clips) {
                        if (shown.clip != clip) continue;
                        if (!shown.withRun) return &shown;
                        running = &shown;
                    }
                    return running;
                }

                // Null for a clip no slot has.
                const BodyPlay* PlayWith(int child, int clip) const {
                    const BodyPlay* elsewhere = nullptr;
                    for (const BodyPlay& play : moves_.bodyPlays) {
                        if (!ShownIn(play, clip)) continue;
                        if (play.child == child) return &play;
                        if (!elsewhere) elsewhere = &play;
                    }
                    return elsewhere;
                }

                bool Shows(int part) const {
                    const auto& ways = moves_.bodyParts->parts[static_cast<std::size_t>(part)];
                    for (std::size_t way = 0; way < BodyWay::Count; ++way)
                        if (ways[way] >= 0 && pose_.going[way] >= FaintestLayer) return true;
                    return false;
                }

                Pose& pose_;
                const Clips& clips_;
                const Moves& moves_;
                float stride_;
            };

            // What the slot node's child plays for an ability or a slot of the champion's own, null for the others.
            const ChampionMoves::AbilityClips* ChainOf(const Moves& moves, int child, const ChainClip& play) {
                if (play.ability >= 0) return &moves.abilities[static_cast<std::size_t>(play.ability)];
                const auto own = std::ranges::find(moves.deviceSlots, child, &ChampionMoves::DeviceSlot::child);
                return own == moves.deviceSlots.end() ? nullptr : &own->chain;
            }

            // A moment and the newest of a player's points by then.
            struct Moment {
                float clock = 0;
                int index = 0;
            };

            // Puts what the tree's slots play over the body, as its slot node settles them. `acting` is the moment in what they
            // do, `moving` the one in how they go. Skipped as SettleAbilities. Returns when the newest ability that shows began.
            float AddDevicePlays(Pose& pose, BodyPlays& body, const Clips& clips, const Moves& moves, const Stance& stance, const ToggleState& toggle, unsigned skipped, const Doings& doings, std::span<const TrackRecord> points, const Moment& acting, const Moment& moving, const Motion& motion) {
                const auto [clock, index] = acting;
                const bool shoots = stance.fires > 0 || stance.shotsByTree || moves.tree.toggled.fire >= 0;
                const bool reloads = stance.reload >= 0 || !moves.tree.reloads.clips.empty();
                const SlotNode node(moves.tree, moves.abilities, moves.support, moves.deviceSlots, shoots, reloads, doings);
                SlotNode::Plays begun;
                const auto playOf = [&begun](TreeSlot slot) -> ChainClip& { return begun[static_cast<std::size_t>(slot)]; };
                const Action shot = LatestFire(clips, stance, moves.tree, toggle, doings, points, index, clock, &node);
                const auto byMode = shot.burst && !shot.toggled ? FireByMode(clips, moves.fireModes, moves.tree, doings, *shot.burst, clock) : std::nullopt;
                playOf(TreeSlot::Fire) = byMode ? *byMode : ClipOf(clips, shot, clock);
                if (const auto event = LatestReload(doings, points, index, clock)) playOf(TreeSlot::Reload) = ReloadShownAt(clips, moves.tree, stance.reload, *event, ReloadStateAt(moves.tree.reloads, toggle, motion, doings, *event, clock), clock);
                playOf(TreeSlot::Support) = ShownOf(clips, SupportUsed(clips, moves.support, moves.tree, doings, clock), clock);
                AddAbilityPlays(begun, clips, moves.abilities, moves.deviceSlots, moves.tree, doings, points, index, clock, skipped);

                float newestAbility = 0;
                unsigned fallen = 0; // The slots whose fall node is in the pose, which is one for the whole body.
                const auto show = [&](int child, ChainClip play, unsigned nodes) {
                    const auto* chain = ChainOf(moves, child, play);
                    if (chain) newestAbility = (std::max)(newestAbility, play.use.start);
                    // Since when it shows, as the player's movement has it. A leap may begin with a clip of its own, after which
                    // its fall node comes into the tree.
                    const bool follows = chain && chain->airOnly && chain->start != chain->takeOff;
                    const float shownSince = (follows ? play.began : play.use.start) - (acting.clock - moving.clock);
                    // A slot with a fall node of its own rises, falls and lands as the player does: over what it holds on the
                    // ground, or all through where that is a leap, as Terminus's Shatterfall.
                    const bool falls = chain && chain->jumpDown >= 0 && (play.clip == chain->hold || play.clip == chain->takeOff);
                    const auto addFalls = [&] {
                        if ((fallen >> child) & 1u) return;
                        fallen |= 1u << child;
                        const Falls passed = FallsUntil(points, moving.index, moving.clock, chain->apex.velocity, {doings.flash, doings.slot, moves.tree.haltingDashes});
                        AddAir(pose, clips, FallNode(*chain, shownSince), passed, moving.clock, play.weight);
                    };
                    const bool leaps = falls && (chain->airOnly || chain->takeOff == chain->start);
                    if (leaps) {
                        const int before = pose.count;
                        addFalls();
                        if (pose.count > before || (chain->airOnly && play.clip == chain->hold)) return;
                    }

                    if (falls && play.clip == chain->hold) play.time = HoldTime(clips, *chain, play, shownSince, points, moving.index, moving.clock);
                    if (chain && chain->GoesByDirection(play.clip)) {
                        EachToward(*chain, play, DirectionPartsAt(points, moving.index, shownSince, moving.clock, chain->startTurnRate), [&](const PoseLayer& layer) { body.AddToward(child, layer, nodes); });
                    } else {
                        body.Add(child, {play.clip, play.time, play.weight}, nodes);
                        body.Add(child, {play.shot, play.shotTime, play.weight * play.shotWeight}, nodes);
                    }
                    if (falls && !leaps) addFalls();
                };

                // Each of the tree's nodes settles for itself: legs that only an ability has a clip for go on under a shot. Those
                // that come to the same are one, so that a play that has them all stays in one piece.
                struct Settled {
                    unsigned nodes = 0;
                    SlotNode::Plays plays;
                    std::array<int, SlotNode::Children> order{};
                };
                const auto showAll = [&show](const Settled& settled) {
                    for (const int child : settled.order)
                        if (const ChainClip& play = settled.plays[static_cast<std::size_t>(child)]; play.weight > 0) show(child, play, settled.nodes);
                };
                const auto settle = [&](unsigned nodes) {
                    Settled settled{nodes, begun};
                    settled.order = SettleAbilities(node.On(nodes), settled.plays, clips, moves.abilities, moves.tree, doings, points, index, clock, skipped);
                    return settled;
                };
                if (moves.slotNodes.empty()) {
                    showAll(settle(EveryNode));
                    return newestAbility;
                }
                Settled last = settle(moves.slotNodes.front());
                for (const unsigned nodes : std::span(moves.slotNodes).subspan(1)) {
                    Settled next = settle(nodes);
                    const auto shown = [](const ChainClip& play) { return play.weight > 0 ? std::tuple(play.clip, play.time, play.weight) : std::tuple(-1, 0.0f, 0.0f); };
                    if (std::ranges::equal(last.plays, next.plays, {}, shown, shown))
                        next.nodes |= last.nodes;
                    else
                        showAll(last);
                    last = next;
                }
                showAll(last);
                return newestAbility;
            }

            // The clip of a toggle's switch on or off, which its node holds with the idle slot.
            void AddToggleChange(BodyPlays& plays, const Clips& clips, const ChampionMoves::Toggled& toggled, const ToggleState& toggle) {
                const int clip = toggle.on ? toggled.intro : toggled.outro;
                if (clip < 0 || toggle.since == FLT_MAX || (!toggle.on && toggle.snapped)) return;
                const float length = SecondsOf(clips, clip);
                const float left = toggle.since < length ? 0 : Blended(toggled.blend, toggle.since - length);
                plays.Add(static_cast<int>(TreeSlot::Idle), {clip, (std::min)(toggle.since, length), Blended(toggled.blend, toggle.since) * (1 - left)}, EveryNode);
            }

            InPosture PostureAt(const Moves& moves, const Doings& doings, std::span<const TrackRecord> points, const Moment& acting) {
                for (int ability = 0; ability < static_cast<int>(ChampionMoves::AbilitySlots); ++ability) {
                    if (moves.postures[static_cast<std::size_t>(ability)].run[0] < 0) continue;
                    const auto use = AbilityUse(moves.tree, doings, points, acting.index, acting.clock, ability);
                    if (use && acting.clock >= use->start && acting.clock < use->end) return {ability, acting.clock - use->start};
                }
                return {};
            }

            // What the body plays in place of its stance (Moves::stanceStates) and since when, null for the stance itself.
            struct StanceState {
                const ChampionMoves::AbilityClips* chain = nullptr;
                float since = 0;
            };

            StanceState StanceStateAt(const Moves& moves, const Doings& doings, float clock) {
                constexpr std::uint8_t Generic2 = 0x51;
                // VII lets go of a wall after 5 s (TgDevice_SevenLatch.m_nTotalLatchTime).
                constexpr float Longest = 6;
                if (moves.stanceStates.empty()) return {};
                for (const FlashRecord& record : std::views::reverse(Window(doings.flash, clock - Longest, clock))) {
                    if (record.player != doings.slot || record.slot != ChampionMoves::AbilityEquipSlotOf[MovementAbility] || record.code != Generic2) continue;
                    const std::size_t state = (record.packed >> 24) >> 1;
                    if (state >= moves.stanceStates.size() || !moves.stanceStates[state].Any()) return {};
                    return {&moves.stanceStates[state], record.at};
                }
                return {};
            }

            void AddStanceState(Pose& pose, const Clips& clips, const StanceState& state, float clock) {
                const float into = clock - state.since;
                const float intro = state.chain->start >= 0 ? SecondsOf(clips, state.chain->start) : 0;
                const bool holds = state.chain->hold >= 0 && into >= intro;
                pose.Add({holds ? state.chain->hold : state.chain->start, holds ? Looped(SecondsOf(clips, state.chain->hold), into - intro) : into, 1, state.chain->overJoint});
            }
        } // namespace

        // The size the tree's controls draw joints at, read at the share of each clip played. A joint the tree holds hidden
        // shows while a clip showing keys it in, and the newest layer has the last word. From one size it shows at to another
        // a joint goes with the clip's share.
        void ResizeJoints(Pose& pose, const std::vector<ChampionMoves::ScaleKeys>& scales, const InPosture& posture) {
            constexpr float Showing = 0.5f;
            std::array<Pose::JointSize, Pose::MaxSizes * 2> decided{};
            int count = 0;
            const auto decide = [&](int joint, float size, float share) {
                const auto end = decided.begin() + count;
                auto found = std::find_if(decided.begin(), end, [joint](const auto& each) { return each.joint == joint; });
                const float before = found != end ? found->size : 1;
                if (before >= Showing && size >= Showing) {
                    size = std::lerp(before, size, share);
                } else if (share < Showing) {
                    return;
                }
                if (found == end) {
                    if (count == static_cast<int>(decided.size())) return;
                    ++count;
                }
                *found = {joint, size};
            };

            struct Grows {
                int joint = -1;
                float by = 0;
                std::array<float, 3> move{};
            } grows;
            for (const auto& scale : scales)
                if (scale.clip < 0 && (scale.posture < 0 || scale.posture == posture.ability)) decide(scale.joint, scale.At(posture.since), 1);
            for (int layer = 0; layer < pose.count; ++layer) {
                const auto& each = pose.layers[static_cast<std::size_t>(layer)];
                if (each.additiveTo >= 0) continue;
                const float share = ChampionModel::ShareAt(pose, layer);
                for (const auto& scale : scales) {
                    if (scale.clip != each.clip) continue;
                    const float size = scale.At(each.time);
                    if (scale.move == std::array<float, 3>{}) {
                        decide(scale.joint, size, share);
                        continue;
                    }
                    // A control's strength is what the last clip playing sets it to, however little of that clip shows.
                    decide(scale.joint, size, 1);
                    grows = {scale.joint, size - 1, scale.move};
                }
            }
            if (grows.by > 0) {
                const auto moved = Math::ToMap({grows.move[0] * grows.by, grows.move[1] * grows.by, grows.move[2] * grows.by});
                pose.TurnInModel({grows.joint, {0, 0, 0, 1}, {moved.x, moved.y, moved.z}});
            }
            for (int each = 0; each < count; ++each)
                if (const auto& [joint, size] = decided[static_cast<std::size_t>(each)]; size != 1) pose.Resize(joint, size);
        }

        std::array<float, 4> ControlTurn(const std::array<float, 3>& axis, float degrees, float strength) {
            const auto halfOf = [&](int about) { return Looped(360, degrees * axis[static_cast<std::size_t>(about)]) * std::numbers::pi_v<float> / 360; };
            const float roll = halfOf(0), pitch = halfOf(1), yaw = halfOf(2);
            const float sr = std::sin(roll), cr = std::cos(roll);
            const float sp = std::sin(pitch), cp = std::cos(pitch);
            const float sy = std::sin(yaw), cy = std::cos(yaw);
            const float x = cr * sp * sy - sr * cp * cy, y = -cr * sp * cy - sr * cp * sy, z = cr * cp * sy - sr * sp * cy, w = cr * cp * cy + sr * sp * sy;
            const float side = w < 0 ? -strength : strength;
            const std::array<float, 4> turn{-x * side, -z * side, -y * side, 1 - strength + w * side};
            const float length = std::sqrt(turn[0] * turn[0] + turn[1] * turn[1] + turn[2] * turn[2] + turn[3] * turn[3]);
            if (length <= 0) return {0, 0, 0, 1};
            return {turn[0] / length, turn[1] / length, turn[2] / length, turn[3] / length};
        }

        namespace {
            // How much of a joint a layer covers of what the ones before it show there. The first is the pose the others go over.
            float CoverAt(const Pose& pose, const Clips& clips, int layer, int joint) {
                const PoseLayer& each = pose.layers[static_cast<std::size_t>(layer)];
                if (each.clip < 0 || each.additiveTo >= 0) return 0;
                if (each.startJoint >= 0 && (joint < each.startJoint || joint >= clips.ends[static_cast<std::size_t>(each.startJoint)])) return 0;
                return layer == 0 ? 1 : std::clamp(ChampionModel::ShareAt(pose, layer, joint), 0.0f, 1.0f);
            }

            // How much of a joint some of a pose's clips show, as a control takes its strength from them.
            float ShownBy(const Pose& pose, const Clips& clips, std::span<const int> wanted, int joint) {
                float shown = 0, under = 1;
                for (int layer = pose.count - 1; layer >= 0 && under > 0; --layer) {
                    const float shows = under * CoverAt(pose, clips, layer, joint);
                    if (std::ranges::find(wanted, pose.layers[static_cast<std::size_t>(layer)].clip) != wanted.end()) shown += shows;
                    under -= shows;
                }
                return shown;
            }

            // The aim offsets the clips on the upper body play through, each for as much as they show. Where the tree's aim nodes
            // weren't read, the stance's aim clips as differences from its centre one. With them the hands the tree keeps on a
            // weapon while some of its clips show.
            void AddAim(Pose& pose, const Clips& clips, const Moves& moves, const Stance& stance, float pitch, float side = 0) {
                // Where the game's aim offsets are at their full (TgAnimNodeAimOffset.GetAim).
                constexpr float FullPitch = 17920 * 360.0f / 65536;
                const float aimed = std::clamp(pitch / FullPitch, -1.0f, 1.0f);
                if (moves.aims.empty()) {
                    const int aim = pitch >= 0 ? stance.aimUp : stance.aimDown;
                    if (stance.aimCentre >= 0 && aim >= 0) pose.Add({aim, 0, std::abs(aimed), moves.upperBody, stance.aimCentre});
                    return;
                }

                float under = 1;
                for (int layer = pose.count - 1; layer >= 0 && under > 0; --layer) {
                    const int clip = pose.layers[static_cast<std::size_t>(layer)].clip;
                    const auto [aim, reaches] = clip < 0 ? ChampionMoves::ClipAim{} : moves.clipAims[static_cast<std::size_t>(clip)];
                    float cover = CoverAt(pose, clips, layer, moves.chest);
                    // An aim node stands over all of its branch, also where its clip is on an arm alone, as Talus's shot on the run.
                    if (aim >= 0 && cover < 1)
                        for (const int arm : moves.arms)
                            if (arm >= 0) cover = (std::max)(cover, CoverAt(pose, clips, layer, arm));

                    const float shows = under * cover;
                    under -= shows;
                    if (shows <= 0) continue;
                    for (std::size_t each = 0; each < moves.reaches.size(); ++each) {
                        const auto& [reach, inverted] = moves.reaches[each];
                        if (!reach || ((reaches >> each) & 1) == (inverted ? 1u : 0u)) continue;
                        const auto place = std::ranges::find_if(pose.reaches, [&](const ChampionModel::PoseReach& taken) { return !taken.reach || taken.reach == reach; });
                        if (place == pose.reaches.end()) continue;
                        place->reach = reach;
                        place->strength += shows;
                    }
                    if (aim < 0) continue;
                    const auto& profile = moves.aims[static_cast<std::size_t>(aim)];
                    const auto place = std::ranges::find_if(pose.aims, [&](const ChampionModel::PoseAim& each) { return !each.profile || each.profile == profile; });
                    if (place == pose.aims.end()) continue;
                    place->profile = profile;
                    place->pitch += aimed * shows;
                    place->side += side * shows;
                }
            }

            // The tree's control that rolls a joint as the pawn travels.
            void AddRoll(Pose& pose, const Clips& clips, const ChampionMoves::Roll& roll, float travelled) {
                if (roll.joint < 0 || roll.degreesPerUnit <= 0) return;
                const float strength = ShownBy(pose, clips, roll.clips, roll.joint);
                if (strength > 0) pose.Turn(roll.joint, ControlTurn(roll.axis, roll.degreesPerUnit * travelled, strength));
            }

            // How far a spinner a device drives has turned since it last stood still: the game's spinner speeds up over its
            // spin-up time from the device's Start and slows to rest over its spin-down time from its Stop. A spell of firing
            // starts at rest after a gap long enough to have stopped it.
            float FiringSpin(const ChampionMoves::Spinner& spinner, const Doings& doings, float clock) {
                // Longer than a burst and the slowest spin-down after it (Raum's 6 s).
                constexpr float LookBack = 15;
                // A Start with no Stop after it fires on this long at most, as in recordings that lack the Stop.
                constexpr float LongestWithoutStop = 1;
                constexpr int MostSpans = 64;
                if (doings.slot == NoStreamPlayer) return 0;
                std::array<std::pair<float, float>, MostSpans> spans{};
                int count = 0;
                std::optional<float> started;
                float lastStart = 0;
                for (const FlashRecord& event : Window(doings.flash, clock - LookBack, clock)) {
                    if (event.player != doings.slot || event.slot >= 32 || !(spinner.firingEquips >> event.slot & 1)) continue;
                    const auto code = static_cast<EventCode>(event.code);
                    if (code == EventCode::Start) {
                        if (started && event.at - lastStart > LongestWithoutStop && count < MostSpans) {
                            spans[static_cast<std::size_t>(count++)] = {*started, lastStart + LongestWithoutStop};
                            started.reset();
                        }
                        if (!started) started = event.at;
                        lastStart = event.at;
                    } else if ((code == EventCode::Stop || code == EventCode::Interrupt) && started && count < MostSpans) {
                        spans[static_cast<std::size_t>(count++)] = {*started, event.at};
                        started.reset();
                    }
                }
                if (started && count < MostSpans) spans[static_cast<std::size_t>(count++)] = {*started, (std::min)(clock, lastStart + LongestWithoutStop)};
                if (!count) return 0;

                // The newest spell: back from the newest span while each gap is too short to come to rest.
                int first = count - 1;
                while (first > 0 && spans[static_cast<std::size_t>(first)].first - spans[static_cast<std::size_t>(first) - 1].second < spinner.spinDown)
                    --first;
                // The turn made as the share of full speed climbs or falls linearly from `from` over `seconds`, at `rate`
                // a second up to full or down to rest.
                float share = 0;
                float degrees = 0;
                const auto run = [&](float seconds, float toward, float ramp) {
                    if (seconds <= 0) return;
                    const float rate = ramp > 0 ? 1 / ramp : 1e6f;
                    const float reach = (std::max)(0.0f, (toward - share) * (toward > share ? 1 : -1)) / rate;
                    const float ramping = (std::min)(seconds, reach);
                    const float end = share + (toward > share ? rate : -rate) * ramping;
                    degrees += (share + end) / 2 * ramping * spinner.degreesPerSecond + toward * (seconds - ramping) * spinner.degreesPerSecond;
                    share = seconds >= reach ? toward : end;
                };
                for (int span = first; span < count; ++span) {
                    const auto [from, to] = spans[static_cast<std::size_t>(span)];
                    if (from >= clock) break;
                    if (span > first) run(from - spans[static_cast<std::size_t>(span) - 1].second, 0, spinner.spinDown);
                    run((std::min)(to, clock) - from, 1, spinner.spinUp);
                }
                if (const float stopped = spans[static_cast<std::size_t>(count) - 1].second; clock > stopped) run(clock - stopped, 0, spinner.spinDown);
                return degrees;
            }

            // How far a clockwork spinner has turned, which rests after each of its turns.
            float ClockworkSpin(const ChampionMoves::Spinner& spinner, float clock) {
                const float round = spinner.turning + spinner.resting, rounds = std::floor(clock / round);
                return (rounds * spinner.turning + (std::min)(clock - rounds * round, spinner.turning)) * spinner.degreesPerSecond;
            }

            // Each shot throws the next barrel back, which slides out again (TgSkelControlSingleBone_PistonBarrel). Which one
            // isn't recorded: they take turns by the shot's place in the recording, as the muzzle flashes do.
            void AddBarrels(Pose& pose, const ChampionMoves::Barrels<int>& barrels, const Doings& doings, float clock) {
                constexpr float Depth = 15, SlidesPerSecond = 100;
                for (const ShotRecord& shot : Window(doings.shots, clock - Depth / SlidesPerSecond, clock)) {
                    if (shot.slot > 1) continue;
                    const auto moved = Math::ToMap({0, 0, (clock - shot.at) * SlidesPerSecond - Depth});
                    for (const int joint : barrels[static_cast<std::size_t>(&shot - doings.shots.data()) % barrels.size()])
                        pose.Move({joint, joint, {moved.x, moved.y, moved.z}});
                }
            }

            // Where a flight stands at the moment: going since `since` or over since `ended`, in seconds ago.
            struct Flight {
                bool on = false;
                float since = 0, ended = FLT_MAX;
            };

            // The state bit says when the device fires. A save without state bits still has the ability's
            // flag at the take-off and then a player who doesn't fall and keeps going fast.
            Flight FlightAt(std::span<const TrackRecord> points, int index, float clock) {
                constexpr float LongestFlight = 4, SlowestFlight = 450;
                int at = index;
                while (at > 0 && clock - points[at - 1].at < LongestFlight)
                    --at;
                Flight flight;
                for (; at <= index; ++at) {
                    const TrackRecord& point = points[at];
                    if (!flight.on) {
                        if (!SoarDeviceFiring(point) && (!(point.flags & TrackAbilityF) || Falling(point))) continue;
                        flight.on = true;
                        flight.since = clock - point.at;
                        continue;
                    }
                    const TrackRecord& before = points[at - 1];
                    const float seconds = point.at - before.at, dx = point.x - before.x, dy = point.y - before.y;
                    const bool goesOn = SoarDeviceFiring(before) ? SoarDeviceFiring(point) : !Falling(point) && seconds <= LongestTrackGap && dx * dx + dy * dy >= SlowestFlight * SlowestFlight * seconds * seconds;
                    if (goesOn) continue;
                    flight.on = false;
                    flight.ended = clock - point.at;
                }
                return flight;
            }

            void AddSoar(Pose& pose, const Clips& clips, const ChampionMoves::Soar& soar, const Flight& flight, const Motion& motion, float clock, float pitch, float share) {
                const float going = soar.run >= 0 ? RunShare(motion.speed) : 0;
                if (going < 1) AddLooped(pose, clips, soar.idle, clock, share);
                if (going > 0) AddLooped(pose, clips, soar.run, clock, share * going);
                if (soar.intro >= 0 && flight.since < SecondsOf(clips, soar.intro)) {
                    const float length = SecondsOf(clips, soar.intro);
                    pose.Add({soar.intro, flight.since, share * (1 - Eased(length - FadeSeconds, length, flight.since))});
                }
                if (soar.bankCentre < 0) return;
                // From the game's node: m_fMaxYawRate is 16384 engine units a second. Its native code is unread.
                constexpr float FullBankTurn = 90;
                const int side = motion.turn >= 0 ? soar.bankRight : soar.bankLeft;
                if (side >= 0) pose.Add({side, 0, (std::min)(std::abs(motion.turn) / FullBankTurn, 1.0f), -1, soar.bankCentre});
                const int upDown = pitch >= 0 ? soar.bankUp : soar.bankDown;
                if (upDown >= 0) pose.Add({upDown, 0, (std::min)(std::abs(pitch) / 90, 1.0f), -1, soar.bankCentre});
            }

            void AddSoarOutro(Pose& pose, const Clips& clips, int outro, float ended) {
                const float length = SecondsOf(clips, outro);
                constexpr float FadeOut = 0.15f;
                if (ended < length) pose.Add({outro, ended, Eased(0, FadeOut, length - ended)});
            }

            Pose DancePose(const ChampionAssets::Emote& emote, float since, float speed) {
                const Clips& clips = *emote.clips;
                Pose pose;
                const float lead = emote.start >= 0 ? SecondsOf(clips, emote.start) : 0;
                const float loopFrom = emote.loop >= 0 ? lead - (std::min)(emote.loopFadesIn, lead) : lead;
                if (emote.start >= 0 && (since < loopFrom || emote.loop < 0)) {
                    pose.Add({emote.start, since});
                } else {
                    const int loop = emote.still >= 0 && RunShare(speed) < 0.5f ? emote.still : emote.loop;
                    AddLooped(pose, clips, loop, since - loopFrom);
                    // Blended into the loop, as the game's blend nodes do, since few start clips end on the loop's pose.
                    constexpr float IntoLoopSeconds = 0.25f;
                    if (emote.start >= 0 && loopFrom < lead) {
                        if (since < lead) pose.Add({emote.start, since, 1 - Eased(loopFrom, lead, since)});
                    } else if (emote.start >= 0 && since < lead + IntoLoopSeconds) {
                        pose.Add({emote.start, lead, 1 - Eased(lead, lead + IntoLoopSeconds, since)});
                    }
                }
                ResizeJoints(pose, emote.scales);
                return pose;
            }
        } // namespace

        void AddMovingParts(Pose& pose, const Clips& clips, const ChampionMoves::MovingParts& parts, const Doings& doings, float clock) {
            const auto strengthOf = [&](const ChampionMoves::ControlStrength& strength, int joint) {
                if (!strength.byClips) return strength.most;
                const float shown = (std::min)(ShownBy(pose, clips, strength.clips, joint), 1.0f);
                return strength.inverted ? 1 - shown : shown;
            };

            for (const auto& spinner : parts.spinners) {
                const float strength = strengthOf(spinner.strength, spinner.joint);
                if (strength <= 0) continue;
                const float degrees = spinner.firingEquips ? FiringSpin(spinner, doings, clock) : spinner.turning > 0 ? ClockworkSpin(spinner, clock) : spinner.degreesPerSecond * clock;
                pose.Turn(spinner.joint, ControlTurn(spinner.axis, degrees, strength));
            }
            for (const auto& sway : parts.sways) {
                const float swung = strengthOf(sway.strength, sway.joint) * std::cos(Looped(1, sway.perSecond * clock) * 2 * std::numbers::pi_v<float>);
                const float x = sway.reach[0] * swung, y = sway.reach[1] * swung, z = sway.reach[2] * swung;
                if (!sway.turns) {
                    const auto moved = Math::ToMap({x, y, z});
                    pose.Move({sway.joint, sway.frame, {moved.x, moved.y, moved.z}});
                } else if (const float angle = std::hypot(x, y, z); angle > 0) {
                    const float share = -std::sin(angle / 2) / angle;
                    pose.TurnInModel({sway.joint, {x * share, z * share, y * share, std::cos(angle / 2)}});
                }
            }
            for (const auto& lock : parts.locks) {
                const float shown = strengthOf(lock.strength, lock.joint);
                const float strength = lock.snapsAt <= 0 ? shown : shown >= lock.snapsAt ? 1.0f : 0.0f;
                if (strength > 0) pose.Lock({lock.joint, lock.target, lock.turnsOnly, strength});
            }
            if (!parts.barrels[0].empty()) AddBarrels(pose, parts.barrels, doings, clock);
            for (const auto& loop : parts.loops)
                pose.Add({loop.clip, Looped(SecondsOf(clips, loop.clip), clock * loop.rate), 1, loop.joint});
        }
    } // namespace Detail

    namespace {
        using namespace Detail;
    } // namespace

    double Fall::LandsAt() const {
        return killedAt + std::sqrt(2 * drop / Gravity);
    }

    Position Fall::At(double time) const {
        const double since = (std::max)(time - killedAt, 0.0);
        return {from.x + speed.x * since, from.y + speed.y * since, from.z + speed.z * since - (std::min)(Gravity * since * since / 2, drop)};
    }

    namespace {
        // Someone killed, from then on.
        Stand ChooseDead(const ChampionAssets::Model& model, const Track& track, const Doings& doings, int player, double time, float yaw, float pitch, double lead) {
            const Fall& fall = *track.fall;
            const TrackRecord& last = track.points.back();
            const Stance& stance = StanceAt(model.moves, last);
            const double landsAt = fall.LandsAt();
            const double heldFrom = fall.death == Death::Covered ? landsAt : fall.death == Death::Executed ? fall.killedAt : DBL_MAX;
            // In their last pose, or as a polymorph has none of those in the first after it.
            if (time >= heldFrom) time = std::nextafter(static_cast<float>(heldFrom), Polymorphed(last) ? FLT_MAX : 0.0f);
            if (time >= landsAt && stance.death >= 0) {
                const Clips& clips = *model.clips;
                Pose pose;
                pose.swappedWeapon = &stance == &model.moves.swapped;
                pose.dying = true;
                pose.Add({stance.death, (std::min)(static_cast<float>(time - landsAt), LastFrame(SecondsOf(clips, stance.death)))});
                ResizeJoints(pose, model.moves.scales);
                return {pose, yaw};
            }

            // Points of the fall and of standing after it, on from theirs, and one ahead of the moment as in any track.
            constexpr double FallStep = 0.1;
            constexpr double StandStep = 0.5;
            std::vector<TrackRecord> points(track.points.begin(), track.points.end());
            for (double at = fall.killedAt, step = 0; at < time + step; at += step) {
                const bool falls = at < landsAt;
                const Position place = fall.At(at);
                points.push_back({static_cast<float>(at), static_cast<float>(place.x), static_cast<float>(place.y), static_cast<float>(place.z), last.yaw, last.pitch, (last.flags & TrackActiveQ) | (falls ? TrackFalling : 0)});
                step = falls ? FallStep : StandStep;
            }
            std::vector<float> travelled(track.travelled.begin(), track.travelled.end());
            travelled.resize(points.size(), travelled.back());
            Track onwards = track;
            onwards.points = points;
            onwards.travelled = travelled;
            onwards.ownSteps = {};
            onwards.fall.reset();
            return Choose(model, onwards, doings, player, time, yaw, pitch, nullptr, lead);
        }
    } // namespace

    Stand Choose(const ChampionAssets::Model& model, const Track& track, const Doings& doings, int player, double time, float yaw, float pitch, const ChampionAssets::Emote* emote, double lead) {
        if (track.fall && time >= track.fall->killedAt) return ChooseDead(model, track, doings, player, time, yaw, pitch, lead);

        const auto clock = static_cast<float>(time);
        const TrackRecord* now = PointAt(track, time);
        if (!now || Polymorphed(*now)) return {{}, yaw};
        const auto points = track.Steps();
        const int index = static_cast<int>(now - track.points.data());
        // The moment their doings are read at: the toggles, shots, reloads, abilities and emotes.
        const Moment acting = lead > 0 ? Moment{static_cast<float>(time + lead), static_cast<int>(PointAt(track, time + lead) - track.points.data())} : Moment{clock, index};
        const Moves& moves = model.moves;
        const Clips& clips = *model.clips;
        // Switched off, the toggles leave their stance at once, and the clip back plays over the usual one.
        const ToggleState toggle = ToggledAt(clips, moves.tree.toggled, doings, points[acting.index], acting.clock);
        const bool toggled = InToggledStance(clips, moves.tree.toggled, toggle) && (toggle.on || toggle.since < moves.tree.toggled.blend);
        const Stance& stance = toggled ? moves.tree.toggled.stance : StanceAt(moves, *now);
        Pose pose;
        pose.bodyParts = moves.bodyParts;
        pose.going[ChampionModel::BodyWay::Standing] = 1;
        pose.swappedWeapon = &stance == &moves.swapped;
        // What the tree's controls do to the joints, over whatever clips show.
        const auto addControls = [&](const InPosture& by = {}) {
            AddMovingParts(pose, clips, moves.parts, doings, acting.clock);
            ResizeJoints(pose, moves.scales, by);
        };
        // A posture that holds the whole body in one clip plays it from its start, as its node's child becomes the one in
        // use, and takes over from how they stood in the time the node blends to that child.
        const int held = PostureClip(stance, RecordedPosture(*now));
        const auto* heldInTree = held >= 0 ? TreePosture(moves.treePostures, *now) : nullptr;
        const int heldFirst = held >= 0 ? PostureFirst(points, index) : index;
        const float heldSince = clock - points[heldFirst].at;
        // The node's own clip into a posture covers the change.
        const float heldShare = held >= 0 ? Blended(heldInTree && heldInTree->intro < 0 ? heldInTree->blend : 0, heldSince) : 0;
        if (heldShare >= 1) {
            AddLooped(pose, clips, held, heldSince);
            AddPostureChange(pose, clips, moves.treePostures, points, index, clock, doings);
            addControls();
            return {pose, yaw};
        }

        // The node blends to the posture's child from the child of the posture left, which goes on showing under it.
        const TrackRecord* left = held >= 0 && heldFirst > 0 && points[heldFirst].at - points[heldFirst - 1].at <= LongestTrackGap ? &points[heldFirst - 1] : nullptr;
        if (const int leftHeld = left ? PostureClip(stance, RecordedPosture(*left)) : -1; leftHeld >= 0) {
            AddLooped(pose, clips, leftHeld, clock - points[PostureFirst(points, heldFirst - 1)].at);
            AddLooped(pose, clips, held, heldSince, heldShare);
            addControls();
            return {pose, yaw};
        }

        const auto intoPosture = [&](Stand stand) {
            if (held >= 0) AddLooped(stand.pose, clips, held, heldSince, heldShare);
            return stand;
        };
        // Since is when the clips that turn the body to where it goes came in, by the clock their doings are read at.
        const auto facingIn = [&](const Pose& shown, const Clips& from, const ChampionMoves::MovementTurn& turn, float since) {
            constexpr int Root = 0;
            const float share = turn.clips.empty() ? 0 : ShownBy(shown, from, turn.clips, Root);
            if (share <= 0) return yaw;
            const float heading = HeadingAt(track, time, turn.rate, since - static_cast<float>(lead));
            return yaw + share * std::remainder(heading - yaw, 360.0f);
        };

        const Motion motion = MotionAt(points, index, clock, yaw);
        if (model.ultimateForm && model.ultimateForm->clips) {
            // The champion turns into the form at the Start; the build-up before it plays on their own body.
            constexpr int UltimateAbility = 3;
            const auto use = RecordedUse(doings, points, acting.index, acting.clock, UltimateAbility);
            if (use && acting.clock >= use->start && acting.clock < use->end) {
                const auto& ult = *model.ultimateForm;
                const float into = acting.clock - use->start;
                const float introSeconds = ult.intro >= 0 ? SecondsOf(*ult.clips, ult.intro) : 0;
                Pose ultPose;
                if (ult.intro >= 0 && into < introSeconds)
                    ultPose.Add({ult.intro, into});
                else
                    AddLooped(ultPose, *ult.clips, ult.loop, into - introSeconds);
                ResizeJoints(ultPose, ult.scales);
                return {ultPose, yaw, false, true};
            }
        }

        const auto dance = EmoteAt(doings, acting.clock);
        if (dance && emote) {
            const Pose danced = DancePose(*emote, acting.clock - dance->start, motion.speed);
            const bool turnsLater = emote->start >= 0 && !emote->movementTurn.TurnsWith(emote->start);
            const float turnsSince = dance->start + (turnsLater ? SecondsOf(*emote->clips, emote->start) : 0);
            return {danced, facingIn(danced, *emote->clips, emote->movementTurn, turnsSince), true};
        }
        const Flight flight = moves.soar.idle >= 0 ? FlightAt(points, index, clock) : Flight{};
        const float flying = flight.on ? Eased(0, FadeSeconds, flight.since) : 0;
        const InPosture inPosture = PostureAt(moves, doings, points, acting);
        const int posture = inPosture.ability;
        constexpr int DifferentIds = 97;
        constexpr float IdleOffsetPerId = 0.37f;
        const float idleTime = clock + (player % DifferentIds) * IdleOffsetPerId;
        const auto* inTree = held < 0 ? TreePosture(moves.treePostures, *now) : left ? TreePosture(moves.treePostures, *left) : nullptr;
        const Stance& moving = posture >= 0 ? moves.postures[static_cast<std::size_t>(posture)] : inTree ? inTree->stance : stance;
        const Walker walker{clips, moves, points, doings, static_cast<float>(lead)};
        const LegTimes times = LegTimesAt(walker, moving, index, clock, idleTime);
        const CalmShown calm = &moving == &moves.stance ? CalmAt(moves.calm, doings.states, clock) : CalmShown{};
        const LegTimes calmTimes = calm.share > 0 ? CalmTimesAt(walker, calm, index, clock, idleTime) : LegTimes{};
        BodyPlays plays(pose, clips, moves, StrideAt(clips, moving.run, moving.gait, times.run));
        TurnShown turned;
        if (flying < 1) {
            if (Climbing(*now) && stance.climb >= 0) {
                AddLooped(pose, clips, stance.climb, clock - ClimbStart(points, index));
            } else {
                // The booster's clips stand in for the usual stance's alone, under the same fall node.
                const float boosting = &moving == &stance ? BoosterShare(moves.tree, doings, acting.clock) : 0;
                const Running running = RunningAt(points, index, clock, moving.gait);
                const Falls falls = FallsUntil(points, index, clock, 0, {doings.flash, doings.slot, moves.tree.haltingDashes});
                float airborne = 0;
                if (moving.idle < 0 && moving.run[0] < 0 && moves.tree.stanceBySpeed.size() > 1)
                    AddBySpeed(pose, clips, moves.tree.stanceBySpeed, motion, clock);
                else if (boosting < 1 && calm.share < 1)
                    AddLegs(pose, clips, moving, running, points, index, clock, times);
                if (boosting > 0) AddLocomotion(pose, clips, moves.tree.flying, RunningAt(points, index, clock, moves.tree.flying.gait), {idleTime}, idleTime, boosting);
                if (calm.share < 1) airborne = AddAir(pose, clips, FallNode(moving, moves.fallBlends), falls, clock);
                if (calm.share > 0) {
                    AddLocomotion(pose, clips, moves.calm.stance, running, calmTimes.standing, calmTimes.run, calm.share);
                    airborne = (std::max)(airborne, AddAir(pose, clips, FallNode(moves.calm.stance, moves.fallBlends), falls, clock, calm.share));
                }
                // The turn in place is the tree's standing in its usual posture. Its clip steps the legs round under the
                // stance's own upper body.
                const bool mostlyCalm = calm.share > 0.5f;
                const ChampionMoves::TurnInPlace& turn = mostlyCalm && moves.calm.turn.Any() ? moves.calm.turn : moves.turn;
                if (turn.Any() && moves.upperBody >= 0 && held < 0 && &moving == &stance && boosting <= 0 && !dance) turned = TurnAt(clips, turn, stance.gait, points, index, clock);
                if (const float share = turned.clip >= 0 ? turned.weight * turned.share : 0; share > 0) {
                    pose.Add({turned.clip, turned.time, share});
                    Mixture upperBody(pose, share, moves.upperBody);
                    if (mostlyCalm)
                        AddStanding(upperBody, clips, moves.calm.stance, calmTimes.standing, share);
                    else if (moving.idle >= 0)
                        AddStanding(upperBody, clips, moving, times.standing, share);
                }
                // The slots' own nodes see where a player in the air goes.
                pose.going = GoingOf(airborne > 0 ? RunningAt(points, index, clock, moving.gait, true) : running, airborne, turned.clip >= 0 ? turned.weight : 0);
            }
            if (held < 0) AddPostureChange(pose, clips, moves.treePostures, points, index, clock, doings, &stance);
            AddToggleChange(plays, clips, moves.tree.toggled, toggle);
        }
        if (flight.on) {
            AddSoar(pose, clips, moves.soar, flight, motion, clock, pitch, flying);
            addControls();
            return intoPosture({pose, yaw});
        }
        if (moves.soar.outro >= 0) AddSoarOutro(pose, clips, moves.soar.outro, flight.ended);
        if (moves.emote >= 0 && dance) {
            AddLooped(pose, clips, moves.emote, acting.clock - dance->start);
            addControls();
            return intoPosture({pose, yaw});
        }

        // Evie's soar has its own clips above, as a posture of the whole body has. That one is what its ability holds, after the
        // clip the ability opens with, as Khan raising his shield.
        const auto* chain = posture >= 0 ? &moves.abilities[static_cast<std::size_t>(posture)] : nullptr;
        const bool opens = chain && chain->hold >= 0 && chain->start >= 0 && inPosture.since < SecondsOf(clips, chain->start);
        const bool wholePosture = chain && chain->overJoint < 0 && !opens;
        const StanceState state = StanceStateAt(moves, doings, acting.clock);
        if (state.chain) {
            AddStanceState(pose, clips, state, acting.clock);
            // A state of the whole body holds still in the world while its aim follows the look from there. The tree turns it to
            // the wall it is on (TgSkelCon_RotateToNormal), but the game tells only its own player which way that is
            // (TgPawn_Seven.UpdateSevenSkelNormal): everyone else sees it along the world's x.
            const bool still = state.chain->overJoint < 0;
            constexpr float FullSide = 90;
            const float turnedSince = std::remainder(yaw - SpotAt(points, index, state.since - static_cast<float>(lead)).yaw, 360.0f);
            AddAim(pose, clips, moves, stance, pitch, still ? std::clamp(turnedSince / FullSide, -1.0f, 1.0f) : 0);
            addControls();
            return {pose, still ? 0 : yaw};
        }

        const unsigned skipped = (moves.soar.idle >= 0 ? 1u << MovementAbility : 0u) | (wholePosture ? 1u << posture : 0u);
        const float newestAbility = AddDevicePlays(pose, plays, clips, moves, stance, toggle, skipped, doings, points, acting, {clock, index}, motion);
        AddAim(pose, clips, moves, stance, pitch);
        AddRoll(pose, clips, moves.roll, TravelledAt(track, index, clock));
        addControls(inPosture);
        if (moves.facesMovement) return intoPosture({pose, yaw + motion.direction * RunShare(motion.speed)});
        // Turned in place, the legs lag behind the look and the upper body turns back to it (the tree's rotator turns the
        // root by the node's share of the tree, and its aim offsets aim from there).
        const float lag = turned.degrees * turned.share;
        // A dash whose tree doesn't turn the body faces where the pawn does, as anything else: who looks round in the air
        // charges backwards.
        if (lag == 0) return intoPosture({pose, facingIn(pose, clips, moves.movementTurn, newestAbility)});
        pose.TurnInModel({moves.upperBody, ControlTurn({0, 0, 1}, lag, 1)});
        return intoPosture({pose, yaw - lag});
    }

    std::optional<Polymorph> PolymorphAt(const Track& track, double time) {
        // EPolymorphType by number, with the assemblies TgPawn's constants name for each.
        constexpr std::array<int, 3> Assemblies = {0, 5599, 8998};
        // Longer than any polymorph lasts, so a stretch needn't be walked to its start.
        constexpr int LongestWalk = 200;
        const TrackRecord* now = PointAt(track, time);
        const std::uint32_t kind = now ? (now->flags >> TrackPolymorphShift) & TrackPolymorphMask : 0;
        if (kind == 0 || kind >= Assemblies.size()) return std::nullopt;
        const TrackRecord* first = now;
        while (first > track.points.data() && now - first < LongestWalk && ((first[-1].flags >> TrackPolymorphShift) & TrackPolymorphMask) == kind && first->at - first[-1].at <= LongestTrackGap)
            --first;
        return Polymorph{Assemblies[kind], first->at};
    }

    std::optional<PolymorphChange> LastPolymorphChange(const Track& track, double time, double within) {
        const auto kindOf = [](const TrackRecord& point) { return (point.flags >> TrackPolymorphShift) & TrackPolymorphMask; };
        const TrackRecord* point = PointAt(track, time);
        if (!point) return std::nullopt;
        if (track.fall && time >= track.fall->killedAt && kindOf(*point)) {
            if (time - track.fall->killedAt > within) return std::nullopt;
            return PolymorphChange{static_cast<float>(track.fall->killedAt), kindOf(*point), 0};
        }
        for (; point > track.points.data() && time - point->at <= within; --point)
            if (kindOf(*point) != kindOf(point[-1]) && point->at - point[-1].at <= LongestTrackGap) return PolymorphChange{point->at, kindOf(point[-1]), kindOf(*point)};
        return std::nullopt;
    }

    Stand ChoosePolymorphed(const ChampionAssets::Model& shape, const Track& track, int player, double time, float yaw) {
        constexpr int DifferentIds = 97;
        constexpr float IdleOffsetPerId = 0.37f;
        const auto clock = static_cast<float>(time);
        const auto polymorph = PolymorphAt(track, time);
        if (!polymorph || !shape.clips) return {{}, yaw};
        const auto points = track.Steps();
        const int index = static_cast<int>(PointAt(track, time) - track.points.data());
        const Clips& clips = *shape.clips;
        const Stance& stance = shape.moves.stance;
        const float loopTime = clock + (player % DifferentIds) * IdleOffsetPerId;
        Pose pose;
        AddLocomotion(pose, clips, stance, RunningAt(points, index, clock, stance.gait), {loopTime}, loopTime);
        AddAir(pose, clips, FallNode(stance, shape.moves.fallBlends), FallsUntil(points, index, clock), clock);
        const int arrival = shape.moves.tree.introduction;
        if (const float into = clock - polymorph->began; arrival >= 0 && into < SecondsOf(clips, arrival)) pose.Add({arrival, into});
        return {pose, yaw};
    }

    Stand ChooseArrived(const ChampionAssets::Model& model, const Track& track, const Doings& doings, int player, double time, float since, float yaw, float pitch, double lead) {
        // TgPawn_ImaniAvatar's tick readies the introduction as the pawn arrives (ScriptPrepareIntroAnim sets
        // c_fIntroPreparationTime), holding its first frame, and plays it once that time is up.
        constexpr float Readied = 1;
        Stand stand = Choose(model, track, doings, player, time, yaw, pitch, nullptr, lead);
        const int introduction = model.moves.tree.introduction;
        if (introduction >= 0 && since < Readied + SecondsOf(*model.clips, introduction)) stand.pose.Add({introduction, (std::max)(since - Readied, 0.0f)});
        return stand;
    }

    Pose HeldIn(const ChampionAssets::Model& model, std::size_t ability, float since) {
        const auto& chain = model.moves.abilities[ability];
        const Clips& clips = *model.clips;
        Pose pose;
        const float lead = chain.start >= 0 ? SecondsOf(clips, chain.start) : 0;
        if (chain.start >= 0 && (since < lead || chain.hold < 0))
            pose.Add({chain.start, std::clamp(since, 0.0f, lead)});
        else if (chain.hold >= 0)
            AddLooped(pose, clips, chain.hold, since - lead);
        ResizeJoints(pose, model.moves.scales);
        return pose;
    }

    std::vector<ClipShown> ClipsShown(const Pose& pose, const Moves* moves) {
        constexpr float NotifyWeightThreshold = 0.01f;
        std::vector<ClipShown> shown;
        std::vector<float> weights;
        // How much the layers over the one looked at leave of it where they leave the most.
        float uncovered = 1;
        const auto leftUnder = [&](int first, int last) {
            const auto& shares = pose.bodyParts->shares;
            float left = shares.empty() ? 1.0f : 0.0f;
            for (std::size_t joint = 0; left < 1 && joint < shares.front().size(); ++joint) {
                float here = 1;
                for (int each = first; each <= last; ++each)
                    here *= 1 - ChampionModel::ShareAt(pose, each, static_cast<int>(joint));
                left = (std::max)(left, here);
            }
            return left;
        };
        int lastOfPlay = -1; // Of layers that share their place.
        for (int each = pose.count - 1; each >= 0; --each) {
            const auto& layer = pose.layers[static_cast<std::size_t>(each)];
            const float weight = each > 0 ? uncovered * std::clamp(ChampionModel::ShareAt(pose, each), 0.0f, 1.0f) : uncovered;
            if (layer.part >= 0) {
                if (lastOfPlay < 0) lastOfPlay = each;
                if (!layer.beside) {
                    uncovered *= leftUnder(each, lastOfPlay);
                    lastOfPlay = -1;
                }
            } else if (layer.startJoint < 0 && layer.additiveTo < 0) {
                uncovered -= weight;
            }
            if (layer.clip < 0) continue;
            const auto known = static_cast<std::size_t>(std::ranges::find(shown, layer.clip, &ClipShown::clip) - shown.begin());
            if (known == shown.size()) {
                shown.emplace_back();
                weights.push_back(-1);
            }
            if (weight <= weights[known]) continue;
            shown[known] = {layer.clip, layer.time, weight >= NotifyWeightThreshold};
            weights[known] = weight;
        }
        if (!moves) return shown;

        const auto ofOneNode = [moves](int one, int other) {
            const auto ofRun = [&](const auto& run) { return std::ranges::find(run, one) != run.end() && std::ranges::find(run, other) != run.end(); };
            const auto ofStance = [&](const Stance& stance) { return ofRun(stance.run) || std::ranges::any_of(stance.fasterRuns, ofRun, &ChampionMoves::FasterRun::run); };
            const auto ofPlay = [&](const ChampionMoves::BodyPlay& play) {
                const auto& clips = play.on.front().clips;
                const auto first = std::ranges::find(clips, one, &ChampionMoves::BodyPlay::Shown::clip), second = std::ranges::find(clips, other, &ChampionMoves::BodyPlay::Shown::clip);
                return first != clips.end() && second != clips.end() && first->set >= 0 && first->set == second->set;
            };
            return ofStance(moves->stance) || ofStance(moves->swapped) || ofStance(moves->calm.stance) || ofStance(moves->tree.toggled.stance) || std::ranges::any_of(moves->postures, ofStance) || std::ranges::any_of(moves->bodyPlays, ofPlay);
        };
        for (std::size_t each = 0; each < shown.size(); ++each)
            for (std::size_t other = 0; other < shown.size() && shown[each].sends; ++other)
                shown[each].sends = weights[other] <= weights[each] || !ofOneNode(shown[each].clip, shown[other].clip);
        return shown;
    }

    std::optional<float> PlayedPast(std::span<const ClipShown> before, const ClipShown& now, float length, float at, float seconds) {
        if (!now.sends) return std::nullopt;
        // No clip plays at more times its own rate than this. One that went further was put there.
        constexpr float FastestRate = 6;
        const float furthest = FastestRate * seconds;
        const auto was = std::ranges::find(before, now.clip, &ClipShown::clip);
        if (was != before.end()) {
            const float played = now.time - was->time;
            if (played >= 0 && played <= furthest) return at >= was->time && at < now.time ? std::optional((now.time - at) * seconds / played) : std::nullopt;
            const float around = played + length;
            if (played < 0 && around <= furthest) {
                if (at >= was->time) return (now.time + length - at) * seconds / around;
                return at < now.time ? std::optional((now.time - at) * seconds / around) : std::nullopt;
            }
        }
        const float from = now.time <= furthest ? 0 : now.time - seconds;
        return at >= from && at < now.time ? std::optional((std::min)(now.time - at, seconds)) : std::nullopt;
    }

    double LastOnGround(const Track& track, double time) {
        const TrackRecord* now = PointAt(track, time);
        if (!now) return time;
        const auto& points = track.points;
        const int index = static_cast<int>(now - points.data()), count = static_cast<int>(points.size());
        const auto stands = [&](int at) { return !Falling(points[at]) && ((points[at].flags >> TrackPhysicsShift) & TrackPhysicsMask) == 0; };
        const auto joined = [&](int at) { return at < count && points[at].at - points[at - 1].at <= LongestTrackGap; };
        if (Falling(*now) && joined(index + 1) && stands(index + 1) && time >= FallAround(points, index, 0, {}).end) return time;

        int stood = index;
        while (stood >= 0 && !stands(stood))
            --stood;
        if (stood < 0) return time;
        const double left = stood == index ? time : points[stood].at;
        if (!joined(stood + 1) || !Falling(points[stood + 1])) return left;
        const FallSpan fall = FallAround(points, stood + 1, 0, {});
        double began = fall.start;
        for (std::size_t i = 0; i < fall.riseCount; ++i)
            if (fall.rises[i].landed <= time) began = fall.rises[i].from;
        return (std::min)(time, began);
    }
} // namespace MatchLedger::FightPose
