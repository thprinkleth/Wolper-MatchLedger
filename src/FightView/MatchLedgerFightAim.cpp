#include "FightView/MatchLedgerFightAim.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <numbers>
#include <vector>

namespace MatchLedger::FightAim {
    namespace {
        using FightPose::Track;
        // Another player's aim and shots reach this client apart: the server sends where they look from the moves it
        // has, and where a shot went from the shot itself. Measured on real matches as the delay at which the recorded
        // aim agrees best with the shots' own directions: kept aim, centred on its step, arrives 0.015 s ahead of the
        // shots; the points of a recording without aims 0.03 s behind them, and their yaw, the game's smoothed yaw
        // (TgPawn's m_RotationInterpRate of 15 a second), 0.085 s behind.
        constexpr double KeptAhead = 0.015, PointsLate = 0.03, SmoothedLate = 0.085;
        // Another player's kept aim is the lower edge of one of 256 steps a turn; their shots centre half a step higher.
        constexpr double HalfStep = 180.0 / 256;
        // The longest that a turn between two kept aims is taken to have lasted: one the server sent, and one of the
        // recording player's own, kept up to 250 times a second, after a longer stillness with where it ended.
        constexpr double LongestTurnStep = 0.1, LongestOwnTurnStep = 1.0 / 30;
        // A shot's say on the aim lasts while the aim the server sent stays where it was at the shot, and fades over this
        // once it moves on; never beyond the longest hold.
        constexpr double ShotFade = 0.05, LongestHold = LongestTrackGap;
        // A shot further than this from anything the recorded aim does near it shows something else than where its player
        // looked: Imani's locks on, melee and flames sweep.
        constexpr double MostLeftOver = 25;
        // An end point closer than this turns with every unit the eyes are off by.
        constexpr double NearestEnd = 150;
        // How far another player's recorded aim misses where they looked, in degrees as a root mean square, and how quickly
        // that miss changes: misses this far apart in time are as unlike as any two. Measured on real matches against the
        // shots of weapons that go where their player looks (Strix, Kinessa, Lian, Viktor).
        constexpr double KeptMiss = 0.8, MissChanges = 0.08;
        // A weapon's scatter is measured from pairs of its shots no further apart than this, over up to this many shots,
        // and taken to be at least the floor's.
        constexpr double FurthestPair = 0.3, LeastScatter = 0.15;
        constexpr std::size_t MostScatterShots = 300;
        constexpr double Degrees = 57.29577951308232;

        // A curve through values at uneven times: points arrive 0.06 and 0.12 s apart in turn. Its
        // slopes are Catmull-Rom's held back so it never passes a value, since the plain form went
        // 1500 units past a teleport in a real match. A missing point repeats its neighbour.
        double FillIn(const std::array<double, 4>& when, const std::array<double, 4>& value, double time) {
            const double span = when[2] - when[1], through = (value[2] - value[1]) / span;
            const double spanBefore = when[1] - when[0], spanAfter = when[3] - when[2];
            const double before = spanBefore > 0 ? (value[1] - value[0]) / spanBefore : through;
            const double after = spanAfter > 0 ? (value[3] - value[2]) / spanAfter : through;
            const auto slope = [](double in, double inSpan, double out, double outSpan) {
                if (in * out <= 0) return 0.0;
                const double limit = 3 * (std::min)(std::abs(in), std::abs(out));
                return std::clamp((in * inSpan + out * outSpan) / (inSpan + outSpan), -limit, limit);
            };

            const double u = (time - when[1]) / span, u2 = u * u, u3 = u2 * u;
            return (2 * u3 - 3 * u2 + 1) * value[1] + (u3 - 2 * u2 + u) * span * slope(before, spanBefore, through, span) + (3 * u2 - 2 * u3) * value[2] + (u3 - u2) * span * slope(through, span, after, spanAfter);
        }

        // The points either side of a moment and the ones beyond them, each of those repeating its neighbour where it is
        // missing or doesn't join up.
        struct Stretch {
            const TrackRecord *before, *from, *to, *after;
            std::array<double, 4> When() const {
                return {before->at, from->at, to->at, after->at};
            }
        };

        std::optional<Stretch> StretchAt(std::span<const TrackRecord> points, double time) {
            const auto next = std::upper_bound(points.begin(), points.end(), time, [](double at, const TrackRecord& point) { return at < point.at; });
            if (next == points.begin() || next == points.end()) return std::nullopt;
            const auto joined = [](const TrackRecord& first, const TrackRecord& second) { return second.at > first.at && second.at - first.at <= LongestTrackGap; };
            const TrackRecord& from = next[-1];
            const TrackRecord& to = *next;
            if (!joined(from, to)) return std::nullopt;
            return Stretch{next - points.begin() >= 2 && joined(next[-2], from) ? &next[-2] : &from, &from, &to, points.end() - next >= 2 && joined(to, next[1]) ? &next[1] : &to};
        }

        // The aim the points themselves hold. Where they don't join up, the nearest one's.
        std::optional<Aim> PointsAim(std::span<const TrackRecord> points, double time) {
            if (points.empty()) return std::nullopt;
            const auto stretch = StretchAt(points, time);
            if (!stretch) {
                const auto next = std::upper_bound(points.begin(), points.end(), time, [](double at, const TrackRecord& point) { return at < point.at; });
                const TrackRecord& nearest = next == points.begin() ? *next : next[-1];
                return Aim{static_cast<float>(nearest.yaw), static_cast<float>(nearest.pitch)};
            }
            const auto& [before, from, to, after] = *stretch;
            // Each step turns the short way round, so a run of them can go past half a circle.
            const double yawTo = from->yaw + std::remainder(static_cast<double>(to->yaw - from->yaw), 360.0);
            const double yawBefore = from->yaw - std::remainder(static_cast<double>(from->yaw - before->yaw), 360.0), yawAfter = yawTo + std::remainder(static_cast<double>(after->yaw - to->yaw), 360.0);
            const auto when = stretch->When();
            return Aim{static_cast<float>(FillIn(when, {yawBefore, static_cast<double>(from->yaw), yawTo, yawAfter}, time)), static_cast<float>(FillIn(when, {static_cast<double>(before->pitch), static_cast<double>(from->pitch), static_cast<double>(to->pitch), static_cast<double>(after->pitch)}, time))};
        }

        // The aim a recording kept, which is written when it changes: it turns to the next over the time until that one
        // arrived, or after a longer gap, where the player stood still, holds and then turns over the gap's last turn step.
        // Packets arrive at uneven ticks, so turning over the shortest gap nearby held and then jumped, a judder on every turn.
        Aim KeptAim(const Track& track, double time) {
            constexpr double PerUnit = 360.0 / AimUnitsPerTurn;
            const auto& aims = track.aims;
            const double centre = track.exactAims ? 0 : HalfStep;
            const auto degrees = [centre](const AimRecord& aim) { return Aim{static_cast<float>(aim.yaw * PerUnit + centre), static_cast<float>(aim.pitch * PerUnit + centre)}; };
            const auto next = std::upper_bound(aims.begin(), aims.end(), time, [](double at, const AimRecord& aim) { return at < aim.at; });
            if (next == aims.begin()) return degrees(*next);
            const AimRecord& from = next[-1];
            if (next == aims.end()) return degrees(from);
            const AimRecord& to = *next;
            const double step = (std::min)(static_cast<double>(to.at - from.at), track.own ? LongestOwnTurnStep : LongestTurnStep);
            const double mix = std::clamp(1 - (to.at - time) / (std::max)(step, 0.001), 0.0, 1.0);
            const Aim held = degrees(from);
            return Aim{static_cast<float>(held.yaw + static_cast<std::int16_t>(to.yaw - from.yaw) * PerUnit * mix), static_cast<float>(held.pitch + (to.pitch - from.pitch) * PerUnit * mix)};
        }

        // Another player's kept aim steps 1.4 degrees at a time, which plays back as a judder. A short weighted average
        // either side of the moment evens it out; being an average it never goes past what was kept, nor lags behind it.
        Aim SmoothedKeptAim(const Track& track, double time) {
            constexpr double Spacing = 0.02;
            constexpr std::array<double, 5> Weights{1, 2, 3, 2, 1};
            const Aim middle = KeptAim(track, time);
            double yaw = 0, pitch = 0;
            for (std::size_t index = 0; index < Weights.size(); ++index) {
                const Aim aim = KeptAim(track, time + (static_cast<double>(index) - 2) * Spacing);
                yaw += Weights[index] * std::remainder(static_cast<double>(aim.yaw) - middle.yaw, 360.0);
                pitch += Weights[index] * aim.pitch;
            }
            return Aim{static_cast<float>(middle.yaw + yaw / 9), static_cast<float>(pitch / 9)};
        }

        // A player's aim as recorded, at the moment it was true rather than the moment it arrived.
        std::optional<Aim> Recorded(const Track& track, double time) {
            if (track.exactAims) {
                if (!track.aims.empty() && track.aims.front().at <= time) return KeptAim(track, time);
                return PointsAim(track.points, time);
            }
            const double received = time - KeptAhead;
            if (!track.aims.empty() && track.aims.front().at <= received) return SmoothedKeptAim(track, received);
            const auto aim = PointsAim(track.points, time + PointsLate);
            if (!aim) return aim;
            const auto smoothed = PointsAim(track.points, time + SmoothedLate);
            return Aim{smoothed ? smoothed->yaw : aim->yaw, aim->pitch};
        }

        // The angle between two aims not far apart.
        double Apart(const Aim& first, const Aim& second) {
            return std::hypot(std::remainder(static_cast<double>(first.yaw) - second.yaw, 360.0) * std::cos(second.pitch / Degrees), static_cast<double>(first.pitch) - second.pitch);
        }

        double Eased(double share) {
            return share * share * (3 - 2 * share);
        }

        // How far the weapon's spread may have thrown a shot off where its player looked, in degrees: up to (1 - accuracy) / 2
        // along the view (TgPawn.ModifyAimForDeviceInaccuracy). The server's accuracy arrives in steps about a quarter
        // second apart, so it is taken at its lowest around the shot.
        double SpreadAt(std::span<const MeterRecord> meters, double time) {
            constexpr double Before = 0.1, After = 0.3;
            auto meter = std::upper_bound(meters.begin(), meters.end(), time - Before, [](double at, const MeterRecord& record) { return at < record.at; });
            if (meter != meters.begin()) --meter;
            float lowest = 1;
            for (; meter != meters.end() && meter->at <= time + After; ++meter)
                lowest = (std::min)(lowest, meter->accuracy);
            return std::atan((1 - std::clamp(lowest, 0.0f, 1.0f)) * 0.5) * Degrees;
        }

        // What the recorded aim missed of a shot at its moment, and the share of that beyond what the weapon's spread could
        // have thrown it.
        struct ShotSample {
            double at = 0;
            Aim missed;
            double beyondSpread = 0;
        };

        std::optional<ShotSample> SampleOf(const Track& track, const ShotRecord& shot) {
            if (shot.slot > 1 || (shot.flags & ShotRepeat) || shot.device == track.swingingDevice) return std::nullopt;
            const auto place = PlaceAt(track.points, shot.at);
            if (!place) return std::nullopt;
            const double dx = shot.x - place->x, dy = shot.y - place->y, dz = shot.z - (place->z + track.eyeHeight);
            if (std::hypot(dx, dy, dz) < NearestEnd) return std::nullopt;
            const Aim went{static_cast<float>(std::atan2(dy, dx) * Degrees), static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) * Degrees)};
            const auto aim = Recorded(track, shot.at);
            if (!aim) return std::nullopt;
            // A flick the sent aim caught only late or early still came near the shot around it.
            const auto cameNear = [&] {
                constexpr double Around = 0.1, Step = 0.02;
                for (double shift = -Around; shift <= Around + Step / 2; shift += Step)
                    if (const auto nearby = Recorded(track, shot.at + shift); nearby && Apart(*nearby, went) <= MostLeftOver) return true;
                return false;
            };
            const double off = Apart(went, *aim);
            if (off > MostLeftOver && !cameNear()) return std::nullopt;
            const double spread = SpreadAt(track.meters, shot.at);
            return ShotSample{shot.at, {static_cast<float>(std::remainder(static_cast<double>(went.yaw) - aim->yaw, 360.0)), went.pitch - aim->pitch}, off > spread ? 1 - spread / off : 0};
        }

        double SquaredApart(const Aim& first, const Aim& second) {
            const double yaw = first.yaw - second.yaw, pitch = first.pitch - second.pitch;
            return yaw * yaw + pitch * pitch;
        }

        // How much a weapon's shots scatter about where its player looked, as a mean square: how much more shots close
        // together differ than the recorded aim's misses do over the time between them. Whatever throws them off counts
        // without being named: spread, Ruckus's guns beside his eyes, a projectile's own way. Shots further apart can't tell
        // scatter from a flicking player's misses. The median keeps flicks out, and the pairs that don't differ added to it
        // let a weapon scatter only once enough of its shots show it. Half the squared difference of two shots has a median
        // of ln 2 times either's mean square.
        double MeasuredScatter(const Track& track, const ShotRecord& like) {
            constexpr std::size_t BenefitOfDoubt = 8;
            std::vector<double> beyondDrift(BenefitOfDoubt, 0.0);
            const auto shots = track.shots;
            auto shot = std::lower_bound(shots.begin(), shots.end(), track.points.front().at, [](const ShotRecord& each, double at) { return each.at < at; });
            std::optional<ShotSample> previous;
            for (std::size_t counted = 0; shot != shots.end() && shot->at <= track.points.back().at && counted < MostScatterShots; ++shot) {
                if (shot->device != like.device || shot->mode != like.mode) continue;
                const auto sample = SampleOf(track, *shot);
                if (!sample) continue;
                if (previous && sample->at - previous->at <= FurthestPair) {
                    const double drift = 2 * KeptMiss * KeptMiss * (1 - std::exp(-(sample->at - previous->at) / MissChanges));
                    beyondDrift.push_back(SquaredApart(sample->missed, previous->missed) - drift);
                }
                previous = sample;
                ++counted;
            }
            const auto middle = beyondDrift.begin() + static_cast<std::ptrdiff_t>(beyondDrift.size() / 2);
            std::nth_element(beyondDrift.begin(), middle, beyondDrift.end());
            return (std::max)(0.0, *middle) / (2 * std::numbers::ln2);
        }

        // Measured once for each player's weapon over the stretch of points the track holds, and again only as a live
        // recording's shots grow by a quarter, since At is asked dozens of times a picture.
        double ScatterOf(const Track& track, const ShotRecord& shot) {
            struct Known {
                const TrackRecord* points = nullptr;
                float firstAt = 0;
                const ShotRecord* shots = nullptr;
                std::size_t shotCount = 0;
                int device = 0;
                std::uint8_t mode = 0;
                double scatter = 0;
            };
            constexpr std::size_t MostKnown = 256;
            static std::mutex mutex;
            static std::vector<Known> known;
            std::scoped_lock lock(mutex);
            const auto points = track.points;
            const auto shots = track.shots;
            const auto same = [&](const Known& each) { return each.points == points.data() && each.firstAt == points.front().at && each.shots == shots.data() && each.device == shot.device && each.mode == shot.mode; };
            auto found = std::ranges::find_if(known, same);
            if (found != known.end() && shots.size() < found->shotCount + found->shotCount / 4 + 16) return found->scatter;
            if (found == known.end()) {
                if (known.size() >= MostKnown) known.clear();
                found = known.insert(known.end(), {points.data(), points.front().at, shots.data(), 0, shot.device, shot.mode, 0});
            }
            found->shotCount = shots.size();
            found->scatter = MeasuredScatter(track, shot);
            return found->scatter;
        }

        // A shot's sample, keeping of its miss beyond spread the share the recorded aim's usual miss has in all that sets the
        // shot apart from the aim, its weapon's scatter included: nearly all of it for a weapon that shoots where its player
        // looks, a third for Ruckus, a seventh for Raum.
        std::optional<ShotSample> BelievedSample(const Track& track, const ShotRecord& shot) {
            constexpr double Usual = KeptMiss * KeptMiss;
            auto sample = SampleOf(track, shot);
            if (!sample) return sample;
            const double believed = sample->beyondSpread * Usual / (Usual + (std::max)(ScatterOf(track, shot), LeastScatter * LeastScatter));
            sample->missed = {static_cast<float>(sample->missed.yaw * believed), static_cast<float>(sample->missed.pitch * believed)};
            return sample;
        }

        // When the aim the server sent next moved on after a moment, and when it last did before one, as played back.
        double NextTurn(std::span<const AimRecord> aims, double time) {
            const auto next = std::upper_bound(aims.begin(), aims.end(), time - KeptAhead, [](double at, const AimRecord& aim) { return at < aim.at; });
            return next == aims.end() ? std::numeric_limits<double>::infinity() : next->at + KeptAhead;
        }

        double LastTurn(std::span<const AimRecord> aims, double time) {
            const auto next = std::lower_bound(aims.begin(), aims.end(), time - KeptAhead, [](const AimRecord& aim, double at) { return aim.at < at; });
            return next == aims.begin() ? -std::numeric_limits<double>::infinity() : next[-1].at + KeptAhead;
        }

        // How much of a shot's sample still holds: all of it until the sent aim moves on, then fading out.
        double Say(double sinceShot, double sinceTurn) {
            const double held = sinceTurn <= 0 ? 1 : Eased((std::max)(0.0, 1 - sinceTurn / ShotFade));
            return (std::min)(held, Eased(std::clamp((LongestHold - sinceShot) / ShotFade, 0.0, 1.0)));
        }
    } // namespace
    std::optional<Position> PlaceAt(std::span<const TrackRecord> points, double time) {
        const auto stretch = StretchAt(points, time);
        if (!stretch) return std::nullopt;
        const auto& [before, from, to, after] = *stretch;
        const auto when = stretch->When();
        return Position{FillIn(when, {before->x, from->x, to->x, after->x}, time), FillIn(when, {before->y, from->y, to->y, after->y}, time), FillIn(when, {before->z, from->z, to->z, after->z}, time)};
    }

    std::optional<Aim> KeptAt(const FightPose::Track& track, double time) {
        const double received = track.exactAims ? time : time - KeptAhead;
        if (!track.aims.empty() && track.aims.front().at <= received) return KeptAim(track, received);
        return PointsAim(track.points, track.exactAims ? time : time + SmoothedLate);
    }

    std::optional<Aim> FacingAt(const FightPose::Track& track, double time) {
        if (track.fall) time = (std::min)(time, track.fall->killedAt);
        if (track.own) return Recorded(track, time);
        const auto& aims = track.aims;
        // The points hold the pawn's own turn.
        if (aims.empty() || aims.front().at > time) return PointsAim(track.points, time);

        // TgPawn's m_RotationInterpRate. By then nothing is left of where they faced before.
        constexpr double TurnRate = 15, LookBack = 0.5;
        constexpr double PerUnit = 360.0 / AimUnitsPerTurn;
        const auto first = std::upper_bound(aims.begin(), aims.end(), time - LookBack, [](double at, const AimRecord& aim) { return at < aim.at; });
        auto aim = first == aims.begin() ? first : std::prev(first);
        double at = (std::max)(time - LookBack, static_cast<double>(aim->at));
        double yaw = aim->yaw * PerUnit, pitch = aim->pitch * PerUnit;
        for (; aim != aims.end() && aim->at <= time; ++aim) {
            const auto next = std::next(aim);
            const double until = next == aims.end() ? time : (std::min)(time, static_cast<double>(next->at));
            const double share = 1 - std::exp(-TurnRate * (std::max)(0.0, until - at));
            yaw += std::remainder(aim->yaw * PerUnit - yaw, 360.0) * share;
            pitch += (aim->pitch * PerUnit - pitch) * share;
            at = until;
        }
        return Aim{static_cast<float>(yaw), static_cast<float>(pitch)};
    }

    std::optional<Aim> At(const FightPose::Track& track, double time) {
        if (track.fall) time = (std::min)(time, track.fall->killedAt);
        const auto recorded = Recorded(track, time);
        if (!recorded) return std::nullopt;
        // An exact aim is their controller's, many times a second, while their shots go where the kicked and shaken view
        // pointed. Nothing is left for a shot to correct.
        if (track.exactAims && !track.aims.empty() && track.aims.front().at <= time) return recorded;
        const auto& shots = track.shots;
        const auto later = std::upper_bound(shots.begin(), shots.end(), time, [](double at, const ShotRecord& shot) { return at < shot.at; });
        std::optional<ShotSample> before, after;
        for (auto shot = later; shot != shots.begin() && !before && time - shot[-1].at <= LongestHold; --shot)
            before = BelievedSample(track, shot[-1]);
        for (auto shot = later; shot != shots.end() && !after && shot->at - time <= LongestHold; ++shot)
            after = BelievedSample(track, *shot);
        if (!before && !after) return recorded;

        // Between two shots what the recorded aim missed goes from one's to the other's, so at a shot it is that shot's.
        const double along = before && after ? (time - before->at) / (after->at - before->at) : after ? 1 : 0;
        const double fromBefore = before ? (1 - along) * Say(time - before->at, time - NextTurn(track.aims, before->at)) : 0;
        const double fromAfter = after ? along * Say(after->at - time, LastTurn(track.aims, after->at) - time) : 0;
        const ShotSample none;
        const Aim& first = before ? before->missed : none.missed;
        const Aim& second = after ? after->missed : none.missed;
        return Aim{static_cast<float>(recorded->yaw + first.yaw * fromBefore + second.yaw * fromAfter), static_cast<float>(recorded->pitch + first.pitch * fromBefore + second.pitch * fromAfter)};
    }
} // namespace MatchLedger::FightAim
