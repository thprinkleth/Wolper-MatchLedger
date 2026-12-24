#include "FightView/MatchLedgerFightPoseInternal.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

namespace MatchLedger::FightPose {
    namespace {
        using namespace Detail;
        using ChampionMoves::FallState;

        bool OnMount(const TrackRecord& point) {
            return ((point.flags >> TrackPostureShift) & TrackPostureMask) == TrackPostureMounted;
        }

        bool Joined(const TrackRecord& from, const TrackRecord& to) {
            return to.at > from.at && to.at - from.at <= LongestTrackGap;
        }

        // Units a second along the floor.
        float SpeedOver(const TrackRecord& from, const TrackRecord& to) {
            return std::hypot(to.x - from.x, to.y - from.y) / (to.at - from.at);
        }

        // Degrees the player looked round, clockwise.
        float TurnOver(const TrackRecord& from, const TrackRecord& to) {
            return std::remainder(static_cast<float>(to.yaw - from.yaw), 360.0f);
        }

        // A part of a track that goes without a gap up to a moment, as a ride: the track from its first point on, and the point
        // the moment is at.
        struct JoinedSpan {
            std::span<const TrackRecord> points;
            int index = 0;

            float Start() const {
                return points.front().at;
            }

            // The first stretch is from the first point to the second.
            const TrackRecord& From(int stretch) const {
                return points[static_cast<std::size_t>(stretch) - 1];
            }

            const TrackRecord& To(int stretch) const {
                return points[static_cast<std::size_t>(stretch)];
            }

            bool Has(int stretch) const {
                return stretch > 0 && stretch < static_cast<int>(points.size()) && Joined(From(stretch), To(stretch));
            }

            // How many had begun by the moment.
            int Stretches() const {
                return Has(index + 1) ? index + 1 : index;
            }

            // The moment in the middle of a stretch, the start for the one before the first.
            float Middle(int stretch) const {
                return stretch > 0 ? (From(stretch).at + To(stretch).at) / 2 : Start();
            }
        };

        // From the first point before one that is joined to it and belongs with it.
        template<typename Belongs>
        JoinedSpan SpanTo(const Track& track, const TrackRecord* now, const Belongs& belongs) {
            const TrackRecord* first = now;
            while (first > track.points.data() && belongs(first[-1]) && Joined(first[-1], *first))
                --first;
            return {track.Steps().subspan(static_cast<std::size_t>(first - track.points.data())), static_cast<int>(now - first)};
        }

        // The ride going on at a moment.
        std::optional<JoinedSpan> RideAt(const Track& track, double time) {
            const TrackRecord* now = PointAt(track, time);
            if (!now || !OnMount(*now)) return std::nullopt;
            return SpanTo(track, now, OnMount);
        }

        // How a mount's tree or its rider's has gone between its standing and its running loop by a moment. A loop plays at
        // its own pace and from its start each time it comes into the tree (bAutoPlay), as after a jump, so its time is how
        // long it has been there.
        struct RidePace {
            float running = 0; // As Running::share.
            float idleTime = 0;
            float runTime = 0;
            float leaning = 1; // How far the lean is in the tree, which leaves it out while the standing loop shows.
        };

        // As the tree's speed node ticks them from the ride's first moment, when the mount's mesh is made. Calls played with
        // each loop that plays on: its clip, how far it had got, from when and for how long.
        template<typename Played>
        RidePace PaceAt(const JoinedSpan& ride, const Clips& clips, const ChampionMoves::Ride& moves, float clock, const Played& played) {
            constexpr float LeanBlend = 0.2f;
            const auto& stance = moves.stance;
            const auto& gait = stance.gait;
            const float takesOff = moves.fallBlends.Between(FallState::Standing, FallState::TakeOff);
            RidePace pace;
            const auto play = [&](int clip, float& time, float from, float seconds) {
                if (seconds <= 0) return;
                played(clip, time, from, seconds);
                time += seconds;
            };

            // How long both loops still show once in the air, and how long the landing still takes their place.
            float fades = takesOff, lands = 0;
            const int stretches = ride.Stretches();
            for (int stretch = 1; stretch <= stretches; ++stretch) {
                const TrackRecord &from = ride.From(stretch), &to = ride.To(stretch);
                const float seconds = (std::min)(to.at, clock) - from.at;
                const bool going = SpeedOver(from, to) > gait.above;
                if (stretch == 1) pace.running = going ? 1.0f : 0.0f;

                float shown = seconds, shownFrom = from.at;
                if (stance.jumpDown >= 0 && Falling(to)) {
                    shown = (std::min)(seconds, fades);
                    fades -= shown;
                    lands = stance.land >= 0 ? SecondsOf(clips, stance.land) : 0;
                } else {
                    const float landing = (std::min)(seconds, lands);
                    lands -= landing;
                    shown -= landing;
                    shownFrom += landing;
                    if (shown > 0) {
                        if (fades <= 0) pace.idleTime = pace.runTime = 0;
                        fades = takesOff;
                    }
                }
                if (going && pace.running <= 0) pace.runTime = 0;
                if (!going && pace.running >= 1) pace.idleTime = 0;

                const float changes = (std::min)(shown, going ? (1 - pace.running) * gait.toRun : pace.running * gait.toStand);
                const float stood = going ? changes : shown;
                play(stance.run[0], pace.runTime, shownFrom, going ? shown : changes);
                play(stance.idle, pace.idleTime, shownFrom, stood);
                pace.running = std::clamp(pace.running + (going ? shown / gait.toRun : -shown / gait.toStand), 0.0f, 1.0f);
                pace.leaning = (std::min)((std::max)(pace.leaning - stood / LeanBlend, 0.0f) + (seconds - stood) / LeanBlend, 1.0f);
            }
            return pace;
        }

        // What follows something at a rate a little every frame, as the engine's interpolation does, after some seconds in
        // which that went steadily from one place to another.
        float Followed(float value, float from, float to, float seconds, float rate) {
            if (seconds <= 0) return value;
            const float behind = (to - from) / (seconds * rate);
            return to - behind + (value - from + behind) * std::exp(-rate * seconds);
        }

        // The same over a span, from where it began. TargetAt gives what it follows, in degrees or anything smaller than a
        // turn, a share of the way from the middle of the stretch before to the middle of a stretch, and nothing where it
        // stays as it was. Steps is how many times it is asked on that way.
        template<typename TargetAt>
        float FollowedAt(const JoinedSpan& span, float clock, float rate, int steps, float start, const TargetAt& targetAt) {
            // By then nothing is left of where it was before.
            const float lookBack = 7 / rate;
            const int begun = span.Stretches();
            int first = begun;
            std::optional<float> before;
            while (first > 0 && (clock - span.Middle(first) < lookBack || !(before = targetAt(first, 1.0f))))
                --first;

            // Past the middle of a stretch it is on its way to the next one's.
            const int last = span.Has(begun + 1) ? begun + 1 : begun;
            float value = before.value_or(start), followed = value;
            float reached = span.Middle(first);
            for (int stretch = first + 1; stretch <= last && reached < clock; ++stretch) {
                const float step = (span.Middle(stretch) - reached) / static_cast<float>(steps);
                for (int each = 1; each <= steps && reached < clock; ++each) {
                    const float seconds = (std::min)(step, clock - reached);
                    const auto target = targetAt(stretch, static_cast<float>(each) / static_cast<float>(steps));
                    const float way = target ? std::remainder(*target - followed, 360.0f) * seconds / step : 0;
                    value = Followed(value, followed, followed + way, seconds, rate);
                    followed += way;
                    reached += seconds;
                }
            }
            return Followed(value, followed, followed, clock - reached, rate);
        }

        // Units a second along the floor above which the controls that turn a body to its movement see any.
        constexpr float Moves = 10;

        // When such a control comes in, and where the player looked at that moment.
        struct ComesIn {
            float at = 0;
            float looked = 0;
        };

        // Where TgSkelCon_RotateToVelocity has turned a body by a moment, in degrees of the world, from where it began: to
        // where it goes, only while it moves. As the control comes in it turns to where the player looks until they go on.
        float HeadingOver(const JoinedSpan& span, bool own, float rate, float start, float clock, const std::optional<ComesIn>& comesIn = std::nullopt) {
            // A player who turns back passes through a stop on the way, so it is the speed that goes from one stretch's to the
            // next's. Another player's are read with the stretches beside them, as in RunningAt.
            struct Velocity {
                float x = 0, y = 0;
            };

            const auto velocityOver = [&](int stretch) -> Velocity {
                const TrackRecord& from = span.From(!own && span.Has(stretch - 1) ? stretch - 1 : stretch);
                const TrackRecord& to = span.To(!own && span.Has(stretch + 1) ? stretch + 1 : stretch);
                const float seconds = to.at - from.at;
                return {(to.x - from.x) / seconds, (to.y - from.y) / seconds};
            };

            constexpr int Steps = 4;
            const float above = own ? Moves : SurelyGoing;
            return FollowedAt(span, clock, rate, Steps, start, [&](int stretch, float share) -> std::optional<float> {
                const Velocity now = velocityOver(stretch), before = stretch > 1 ? velocityOver(stretch - 1) : now;
                const float x = before.x + (now.x - before.x) * share, y = before.y + (now.y - before.y) * share;
                if (std::hypot(x, y) > above) return std::atan2(y, x) * 180 / std::numbers::pi_v<float>;
                const float from = span.Middle(stretch - 1), at = from + (span.Middle(stretch) - from) * share;
                if (comesIn && from < comesIn->at && comesIn->at <= at) return comesIn->looked;
                return std::nullopt;
            });
        }

        // Where the mount faces, in degrees of the world: where it goes, or on a seat with runs to every side where its rider
        // looks, as TgSkelCon_RotateToAim turns it. Either only while it moves, and from the world's own yaw of 0: who mounts
        // where they stand sits turned away from where they look until they ride.
        float FacingAt(const JoinedSpan& ride, const ChampionMoves::Ride& moves, bool own, float clock) {
            constexpr float Start = 0;
            if (moves.TurnsToMovement()) return HeadingOver(ride, own, moves.headingRate, Start, clock);
            return FollowedAt(ride, clock, moves.headingRate, 1, Start, [&](int stretch, float) -> std::optional<float> {
                const TrackRecord &from = ride.From(stretch), &to = ride.To(stretch);
                if (SpeedOver(from, to) <= Moves) return std::nullopt;
                return from.yaw + TurnOver(from, to) / 2;
            });
        }

        // Where the player looked at a moment of a span, in degrees.
        float LookedAt(const JoinedSpan& span, float moment) {
            int stretch = span.Stretches();
            while (stretch > 1 && span.From(stretch).at > moment)
                --stretch;
            if (stretch < 1) return span.points.front().yaw;
            const TrackRecord &from = span.From(stretch), &to = span.To(stretch);
            return from.yaw + TurnOver(from, to) * std::clamp((moment - from.at) / (to.at - from.at), 0.0f, 1.0f);
        }

        // How far the lean node has gone toward its right clip, or below 0 its left one, past 1 at more than it shows.
        float LeanAt(const JoinedSpan& ride, const ChampionMoves::Ride& moves, float clock) {
            return FollowedAt(ride, clock, moves.leanRate, 1, 0, [&](int stretch, float) -> std::optional<float> {
                const TrackRecord &from = ride.From(stretch), &to = ride.To(stretch);
                // A seat is upright again once it stands.
                if (moves.seated && SpeedOver(from, to) <= moves.stance.gait.above) return 0.0f;
                return TurnOver(from, to) / ((to.at - from.at) * moves.fullLean);
            });
        }

        Pose RidePose(const Clips& clips, const ChampionMoves::Ride& moves, const JoinedSpan& ride, const RidePace& pace, const Falls& falls, float lean, float clock) {
            Running running;
            running.toward[0] = 1;
            if (!moves.TurnsToMovement()) running = RunningAt(ride.points, ride.index, clock, moves.stance.gait);
            running.share = Math::Smoothstep(pace.running);

            Pose pose;
            AddLocomotion(pose, clips, moves.stance, running, {pace.idleTime}, pace.runTime);
            AddAir(pose, clips, FallNode(moves.stance, moves.fallBlends, ride.Start()), falls, clock);
            const int side = lean >= 0 ? moves.leanRight : moves.leanLeft;
            const float leans = (std::min)(std::abs(lean), 1.0f) * (moves.seated ? 1 : pace.leaning);
            if (moves.leanCentre >= 0 && side >= 0 && leans > FaintestLayer) pose.Add({side, 0, leans, -1, moves.leanCentre});
            return pose;
        }

        Falls FallsOf(const Track& track, double time) {
            return FallsUntil(track.Steps(), static_cast<int>(PointAt(track, time) - track.points.data()), static_cast<float>(time));
        }
    } // namespace

    float Detail::HeadingAt(const Track& track, double time, float rate, float since) {
        // How far back the way they last went is looked for.
        constexpr float LongestStand = 60;
        const JoinedSpan walk = SpanTo(track, PointAt(track, time), [since](const TrackRecord& point) { return since - point.at < LongestStand; });
        const float looked = LookedAt(walk, since);
        return HeadingOver(walk, track.own, rate, looked, static_cast<float>(time), ComesIn{since, looked});
    }

    std::optional<Riding> Ride(const ChampionAssets::Mount& mount, const Track& track, double time) {
        const auto ride = RideAt(track, time);
        if (!ride || Polymorphed(ride->points[static_cast<std::size_t>(ride->index)])) return std::nullopt;
        const auto clock = static_cast<float>(time);
        const Clips &clips = *mount.clips, &riderClips = *mount.riderClips;
        const auto &moves = mount.moves, &riderMoves = mount.riderMoves;
        constexpr auto unheard = [](int, float, float, float) {};
        const Falls falls = FallsOf(track, time);
        const float lean = LeanAt(*ride, moves, clock);

        Riding riding;
        const RidePace pace = PaceAt(*ride, clips, moves, clock, unheard);
        riding.mount = RidePose(clips, moves, *ride, pace, falls, lean, clock);
        riding.yaw = FacingAt(*ride, moves, track.own, clock);

        // The rider's clips are as far through as the mount's (TgAnimNodeMountSync), except on a seat.
        RidePace riderPace = pace;
        if (moves.seated) {
            riderPace = PaceAt(*ride, riderClips, riderMoves, clock, unheard);
        } else {
            const auto inStep = [&](float time, int clip, int riderClip) { return clip < 0 || riderClip < 0 ? time : time * SecondsOf(riderClips, riderClip) / (std::max)(SecondsOf(clips, clip), 0.01f); };
            riderPace.idleTime = inStep(pace.idleTime, moves.stance.idle, riderMoves.stance.idle);
            riderPace.runTime = inStep(pace.runTime, moves.stance.run[0], riderMoves.stance.run[0]);
        }
        riding.rider = RidePose(riderClips, riderMoves, *ride, riderPace, falls, lean, clock);
        ResizeJoints(riding.rider, mount.riderScales);
        return riding;
    }

    std::optional<SaddleChange> SaddleChangeAt(const ChampionAssets::Mount& mount, const Track& track, double time) {
        const TrackRecord* now = PointAt(track, time);
        if (!now) return std::nullopt;
        const bool rides = OnMount(*now);
        const float blend = rides ? mount.riderBlend.in : mount.riderBlend.out;
        for (const TrackRecord* at = now; at > track.points.data() && Joined(at[-1], *at) && time - at->at < blend; --at)
            if (OnMount(at[-1]) != rides) return SaddleChange{at[-1].at, Blended(blend, static_cast<float>(time - at->at))};
        return std::nullopt;
    }

    void TakeOver(Pose& pose, ChampionModel::PoseLeft left) {
        // The controls that size joints go by the same blend.
        for (auto& each : std::span(pose.sizes).first(static_cast<std::size_t>(pose.sizeCount)))
            each.size = std::lerp(1.0f, each.size, left.share);
        for (const auto& each : std::span(left.pose.sizes).first(static_cast<std::size_t>(left.pose.sizeCount))) {
            const auto joint = std::ranges::find(*left.joints, each.joint);
            if (joint == left.joints->end()) continue;
            const int same = static_cast<int>(joint - left.joints->begin());
            const float size = std::lerp(each.size, 1.0f, left.share);
            const auto sized = std::ranges::find(pose.sizes, same, &Pose::JointSize::joint);
            if (sized == pose.sizes.end())
                pose.Resize(same, size);
            else
                sized->size += size - 1;
        }
        pose.left = std::make_shared<const ChampionModel::PoseLeft>(std::move(left));
    }

    std::vector<ClipPlay> MountPlays(const ChampionAssets::Mount& mount, const Track& track, double time) {
        // Longer than any mount's loop and what it starts last.
        constexpr float Shows = 8;
        // Rounding leaves none this long between two stretches of a ride.
        constexpr float Gap = 0.001f;
        std::vector<ClipPlay> plays;
        const auto ride = RideAt(track, time);
        if (!ride || Polymorphed(ride->points[static_cast<std::size_t>(ride->index)])) return plays;
        const auto clock = static_cast<float>(time);
        const Clips& clips = *mount.clips;
        PaceAt(*ride, clips, mount.moves, clock, [&](int clip, float played, float from, float seconds) {
            const float until = from + seconds;
            if (clip < 0 || until < clock - Shows) return;
            const auto last = std::find_if(plays.rbegin(), plays.rend(), [clip](const ClipPlay& play) { return play.clip == clip; });
            if (last != plays.rend() && played > 0 && from - last->ends < Gap) {
                last->ends = last->lasts = until;
                return;
            }
            const float length = (std::max)(SecondsOf(clips, clip), 0.01f);
            plays.push_back({clip, from - Looped(length, played), 1, until, length, true, until, from});
        });
        for (auto& play : plays)
            if (clock - play.ends < Gap) play.ends = play.lasts = FLT_MAX;

        const Falls falls = FallsOf(track, time);
        AddFallPlays(plays, clips, FallNode(mount.moves.stance, mount.moves.fallBlends, ride->Start()), falls, clock);

        // A mount jumps from the ground alone, so one that rises again within a fall touched down between two points and
        // began its landing for a frame.
        constexpr float Frame = 1.0f / 60;
        const int land = mount.moves.stance.land;
        if (land < 0) return plays;
        for (const FallSpan& fall : falls.All())
            for (std::size_t rise = 1; rise < fall.riseCount; ++rise)
                if (const float at = fall.rises[rise].from; at >= ride->Start() && at <= clock) plays.push_back({land, at, 1, at + Frame, SecondsOf(clips, land), false, at + Frame, at});
        return plays;
    }

    std::optional<float> MountedSince(const Track& track, double time) {
        const auto ride = RideAt(track, time);
        return ride ? std::optional(ride->Start()) : std::nullopt;
    }
} // namespace MatchLedger::FightPose
