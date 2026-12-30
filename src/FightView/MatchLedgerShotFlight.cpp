#include "FightView/MatchLedgerShotFlight.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <map>
#include <mutex>
#include <tuple>
#include "Assets/MatchLedgerGameFiles.h"
#include "FightView/MatchLedgerMapLook.h"
#include "FightView/MatchLedgerMapScene.h"

namespace MatchLedger::ShotFlight {
    namespace {
        using Vector = std::array<double, 3>;
        // The pawn's collision cylinder, with a projectile's own few units around it.
        constexpr double PawnRadius = 35 + 8, PawnHalfHeight = 68;
        // A projectile slower than this after a bounce off a floor lies still (TgProj_FreeGrenade.HitWall).
        constexpr double RestSpeed = 20;
        // A floor faces up at least this much, as the game's landing does.
        constexpr double FloorNormalZ = 0.7;
        constexpr int MostBounces = 12;

        Vector Minus(const Position& a, const Position& b) {
            return {a.x - b.x, a.y - b.y, a.z - b.z};
        }

        double Dot(const Vector& a, const Vector& b) {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        Vector Cross(const Vector& a, const Vector& b) {
            return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        }

        double Length(const Vector& v) {
            return std::sqrt(Dot(v, v));
        }

        Position Along(const Position& from, const Vector& by, double share) {
            return {from.x + by[0] * share, from.y + by[1] * share, from.z + by[2] * share};
        }

        Position Lerp(const Position& a, const Position& b, double share) {
            return Along(a, Minus(b, a), share);
        }

        State StateOnLeg(const Leg& leg, double t) {
            const double g = leg.gravity;
            if (leg.drag <= 0) return {{leg.from.x + leg.velocity[0] * t, leg.from.y + leg.velocity[1] * t, leg.from.z + leg.velocity[2] * t + 0.5 * g * t * t}, {leg.velocity[0], leg.velocity[1], leg.velocity[2] + g * t}};
            const double kept = std::exp(-leg.drag * t), covered = (1 - kept) / leg.drag;
            const double settled = g / leg.drag, rising = leg.velocity[2] - settled; // It ends up falling at the speed at which the drag holds it.
            return {{leg.from.x + leg.velocity[0] * covered, leg.from.y + leg.velocity[1] * covered, leg.from.z + rising * covered + settled * t}, {leg.velocity[0] * kept, leg.velocity[1] * kept, rising * kept + settled}};
        }

        // Where a segment first enters an upright cylinder, as a share of the segment, with the side it came in by.
        std::optional<Collision::Hit> EnterCylinder(const Position& from, const Position& to, const Position& center) {
            const Vector d = Minus(to, from);
            const double fx = from.x - center.x, fy = from.y - center.y;
            double enter = 0, leave = 1;
            std::array<float, 3> normal{};
            const double a = d[0] * d[0] + d[1] * d[1];
            const double c = fx * fx + fy * fy - PawnRadius * PawnRadius;
            if (a < 1e-9) {
                if (c > 0) return std::nullopt;
            } else {
                const double b = fx * d[0] + fy * d[1], disc = b * b - a * c;
                if (disc < 0) return std::nullopt;
                const double root = std::sqrt(disc), t0 = (-b - root) / a, t1 = (-b + root) / a;
                enter = (std::max)(enter, t0);
                leave = (std::min)(leave, t1);
                const double hx = fx + d[0] * t0, hy = fy + d[1] * t0, flat = (std::max)(std::hypot(hx, hy), 1e-6);
                normal = {static_cast<float>(hx / flat), static_cast<float>(hy / flat), 0};
            }
            const double low = center.z - PawnHalfHeight - from.z, high = center.z + PawnHalfHeight - from.z;
            if (std::abs(d[2]) < 1e-9) {
                if (low > 0 || high < 0) return std::nullopt;
            } else {
                double t0 = low / d[2], t1 = high / d[2];
                const bool downward = d[2] < 0;
                if (t0 > t1) std::swap(t0, t1);
                if (t0 > enter) {
                    enter = t0;
                    normal = {0, 0, downward ? 1.0f : -1.0f};
                }
                leave = (std::min)(leave, t1);
            }
            if (enter > leave || enter > 1 || leave < 0) return std::nullopt;
            return Collision::Hit{static_cast<float>((std::max)(enter, 0.0)), normal};
        }

        // Where a segment first goes past a distance from a point, as a share of it.
        std::optional<double> LeaveSphere(const Position& from, const Position& to, const Position& center, double radius) {
            const Vector d = Minus(to, from), f = Minus(from, center);
            if (Dot(Minus(to, center), Minus(to, center)) <= radius * radius) return std::nullopt;
            const double a = Dot(d, d), b = Dot(f, d), c = Dot(f, f) - radius * radius;
            if (a < 1e-9) return 0.0;
            const double disc = (std::max)(0.0, b * b - a * c);
            return std::clamp((-b + std::sqrt(disc)) / a, 0.0, 1.0);
        }

        // When a flight comes nearest a point, up to a moment of it.
        float NearestMoment(const Flight& flight, const Position& point, float until) {
            constexpr float Step = 1.0f / 240;
            float best = 0;
            double bestDistance = 1e30;
            for (float t = 0; t <= until; t += Step) {
                const double distance = Length(Minus(StateAt(flight, t).at, point));
                if (distance < bestDistance) {
                    bestDistance = distance;
                    best = t;
                }
            }
            return best;
        }

        // Ends a flight at a moment of it, its normal facing back along it.
        void EndAt(Flight& flight, float at, const Position& stop, End end) {
            std::erase_if(flight.legs, [at](const Leg& leg) { return leg.start > at && leg.start > 0; });
            const State state = StateAt(flight, at);
            const double speed = (std::max)(Length(state.velocity), 1e-6);
            flight.ends = at;
            flight.end = end;
            flight.stop = stop;
            flight.normal = {static_cast<float>(-state.velocity[0] / speed), static_cast<float>(-state.velocity[1] / speed), static_cast<float>(-state.velocity[2] / speed)};
        }

        // A stop read this long after the path came by it had lain or stuck there until then.
        constexpr float LayUntilRead = 0.3f;

        // Lets a recording's stop replace a traced one: the flight then ends at its moment closest to that point, no later than
        // the stop was read where that moment is known. The flight is `ahead` of what the recording says of it.
        void EndNear(Flight& flight, const Position& point, End end, std::optional<float> readAt, float ahead = 0) {
            const float best = NearestMoment(flight, point, (std::min)(flight.ends, readAt.value_or(flight.ends)));
            EndAt(flight, best, point, end);
            flight.recorded = true;
            if (!readAt || *readAt - best <= LayUntilRead + ahead) return;
            flight.legs.push_back({best, point});
            flight.ends = *readAt;
        }

        double DistanceToPath(const Flight& flight, const Position& point) {
            constexpr float Step = 1.0f / 120;
            double best = 1e30;
            for (float t = 0; t <= flight.ends + Step; t += Step)
                best = (std::min)(best, Length(Minus(StateAt(flight, (std::min)(t, flight.ends)).at, point)));
            return best;
        }

        struct Key {
            const Streams* streams = nullptr;
            std::uint8_t shooter = 0;
            std::size_t index = 0;
            int burstIndex = 0;
            bool asSent = false;
            auto operator<=>(const Key&) const = default;
        };

        struct Entry {
            std::weak_ptr<const Streams> streams;
            std::shared_ptr<const Flight> flight;
            float coveredUntil = 0;
            bool working = false;
        };

        // How long before the server sent a spawn it may have left its weapon (LeaveWeapon).
        constexpr double MostLead = 0.5;

        // Whether a spawn goes the way a shot was thrown, apart from what it has fallen by then.
        bool GoesAs(const ProjectileRecord& spawn, const Vector& thrown, float gravity) {
            constexpr double SameWay = 0.99; // About 8 degrees.
            Vector velocity{spawn.vx, spawn.vy, spawn.vz};
            const double level = std::hypot(velocity[0], velocity[1]) / (std::max)(std::hypot(thrown[0], thrown[1]), 1e-6);
            velocity[2] += std::clamp(thrown[2] * level - velocity[2], 0.0, (std::max)(-gravity * MostLead, 0.0));
            const double speed = Length(velocity);
            return speed > 0 && Dot(velocity, thrown) >= SameWay * speed * Length(thrown);
        }

        // The ring's spawn of this shot, if the server sent it here: by the shooter, about when and where they threw it. One of
        // its own mode comes before any other, as Pip's flask and his launcher's shot can leave in the same moment.
        const ProjectileRecord* SpawnOf(std::span<const ProjectileRecord> ring, std::uint8_t shooter, float at, const Vector& thrown, const Ballistics& ballistics) {
            constexpr float Before = 0.2f, After = 0.25f;
            const auto apart = [&](const ProjectileRecord& entry) { return std::pair((entry.fireMode & 0xffff) != ballistics.mode, std::abs(entry.at - at)); };
            const ProjectileRecord* best = nullptr;
            for (const auto& entry : Window(ring, at - Before, at + After)) {
                if (entry.type != 0 || entry.player != shooter || !GoesAs(entry, thrown, ballistics.gravity)) continue;
                if (!best || apart(entry) < apart(*best)) best = &entry;
            }
            return best;
        }

        // A shot's spawn among its mode's (the low word of nOwnerFireModeId), taken in the order the mode fired: by nearness in time
        // alone, a shot fired within about twice the shooter's latency of the one before takes that one's spawn, as Maeve's second
        // dagger did. Kept only if it goes the shot's way; else the nearest.
        const ProjectileRecord* InFiringOrder(std::span<const ProjectileRecord> ring, std::span<const ShotRecord> shots, std::size_t index, std::uint8_t shooter, const ProjectileRecord& nearest, const Vector& thrown, float gravity) {
            constexpr float Before = 0.2f, After = 0.25f, Back = 0.6f;
            const ShotRecord& record = shots[index];
            std::vector<float> fired{record.at};
            for (std::size_t each = index; each-- > 0 && record.at - shots[each].at < Back;) {
                const ShotRecord& earlier = shots[each];
                if (earlier.device == record.device && earlier.mode == record.mode && earlier.slot == record.slot && !(earlier.flags & ShotRepeat) && !RecordedTwice(shots, each)) fired.push_back(earlier.at);
            }
            std::reverse(fired.begin(), fired.end());

            const int mode = nearest.fireMode & 0xffff;
            std::vector<const ProjectileRecord*> spawns;
            for (const auto& entry : Window(ring, fired.front() - Before, record.at + After))
                if (entry.type == 0 && entry.player == shooter && (entry.fireMode & 0xffff) == mode) spawns.push_back(&entry);
            std::size_t next = 0;
            const ProjectileRecord* taken = nullptr;
            for (const float at : fired) {
                while (next < spawns.size() && spawns[next]->at < at - Before)
                    ++next;
                taken = next < spawns.size() && spawns[next]->at <= at + After ? spawns[next++] : nullptr;
            }
            return taken && GoesAs(*taken, thrown, gravity) ? taken : &nearest;
        }

        // The server sends a spawn already moved on along its flight by about its shooter's latency (Sha Lin's arrows 0.11 s,
        // over 1,000 units), and the game shows it from there. Seen from outside it leaves the weapon at the shot instead and,
        // at twice its pace, catches up with where the game has it, or goes straight to its stop where that comes first. A
        // spawn far off the line through the launch is left where it is.
        void LeaveWeapon(Flight& flight, const Position& launch) {
            constexpr double OffLine = 150, CatchingUp = 2;
            const Leg first = flight.legs.front();
            const double speed = Length(first.velocity);
            if (speed < 1e-3) return;
            const Vector ahead = Minus(first.from, launch);
            const double lead = Dot(ahead, first.velocity) / (speed * speed);
            if (std::abs(lead) > MostLead) return;
            const Vector off{ahead[0] - first.velocity[0] * lead, ahead[1] - first.velocity[1] * lead, ahead[2] - first.velocity[2] * lead};
            if (Length(off) > OffLine) return;

            const float joins = (std::max)(first.start, static_cast<float>(lead) - first.start);
            const auto leaveFor = [&launch](const Position& to, float seconds) {
                const Vector way = Minus(to, launch);
                return Leg{0, launch, {way[0] / seconds, way[1] / seconds, way[2] / seconds}};
            };
            if (joins >= flight.ends) {
                flight.shows = 0;
                flight.ends = (std::max)({flight.ends, static_cast<float>(Length(Minus(flight.stop, launch)) / (speed * CatchingUp)), 0.001f});
                flight.legs = {leaveFor(flight.stop, flight.ends)};
                return;
            }
            if (lead <= 0) return;

            flight.shows = 0;
            const auto later = std::upper_bound(flight.legs.begin(), flight.legs.end(), joins, [](float time, const Leg& each) { return time < each.start; });
            const Leg joined = *std::prev(later);
            const State met = StateOnLeg(joined, joins - joined.start);
            std::vector<Leg> legs{leaveFor(met.at, joins), {joins, met.at, met.velocity, joined.gravity, joined.drag}};
            legs.insert(legs.end(), later, flight.legs.end());
            flight.legs = std::move(legs);
        }

        // How hard one falls that left its weapon at this speed.
        float GravityAt(const Ballistics& ballistics, double speed) {
            if (ballistics.leastSpeed <= 0 || ballistics.speed <= ballistics.leastSpeed) return ballistics.gravity;
            const auto drawn = static_cast<float>(std::clamp((speed - ballistics.leastSpeed) / (ballistics.speed - ballistics.leastSpeed), 0.0, 1.0));
            return ballistics.leastSpeedGravity + (ballistics.gravity - ballistics.leastSpeedGravity) * drawn;
        }

        // The projectile row a spawn put out, which the ring keeps above the mode's id in nOwnerFireModeId.
        int SpawnedProjectileOf(const ProjectileRecord& spawn) {
            return static_cast<int>(static_cast<std::uint32_t>(spawn.fireMode) >> 16);
        }

        // The ring's spawn of one projectile of a burst thrown the same way one after another: the one whose turn it was.
        const ProjectileRecord* TurnSpawnOf(std::span<const ProjectileRecord> ring, std::uint8_t shooter, float at, int index, const Burst& burst) {
            constexpr float Before = 0.1f, After = 0.35f;
            for (const auto& entry : Window(ring, at - Before, at + static_cast<float>(burst.count - 1) * burst.secondsApart + After))
                if (entry.type == 0 && entry.player == shooter && SpawnedProjectileOf(entry) == burst.projectile && index-- == 0) return &entry;
            return nullptr;
        }

        // The ring's spawn of one projectile of a fanned burst, whose spawns are read together: with the whole burst there, the
        // one in its place from the left, as each turns further right; else the one turned nearest its own way, if nearer it
        // than to its neighbours' ways.
        const ProjectileRecord* FannedSpawnOf(std::span<const ProjectileRecord> ring, std::uint8_t shooter, float at, const Vector& aim, int index, const Burst& burst) {
            constexpr float Before = 0.2f, After = 0.25f, SameRead = 0.005f;
            constexpr double SameWay = 0.99, Radians = 0.017453292519943295;
            std::vector<const ProjectileRecord*> spawns;
            for (const auto& entry : Window(ring, at - Before, at + After)) {
                if (entry.type != 0 || entry.player != shooter) continue;
                const Vector velocity{entry.vx, entry.vy, entry.vz};
                const double speed = Length(velocity);
                if (speed > 0 && Dot(velocity, aim) / speed >= SameWay) spawns.push_back(&entry);
            }
            if (spawns.empty()) return nullptr;

            const float read = (*std::min_element(spawns.begin(), spawns.end(), [at](const auto* a, const auto* b) { return std::abs(a->at - at) < std::abs(b->at - at); }))->at;
            std::erase_if(spawns, [read](const ProjectileRecord* entry) { return std::abs(entry->at - read) > SameRead; });
            const auto turnFromAim = [&aim](const ProjectileRecord* entry) { return std::atan2(aim[0] * entry->vy - aim[1] * entry->vx, aim[0] * entry->vx + aim[1] * entry->vy); };
            std::sort(spawns.begin(), spawns.end(), [&](const auto* a, const auto* b) { return turnFromAim(a) < turnFromAim(b); });
            if (static_cast<int>(spawns.size()) == burst.count) return spawns[static_cast<std::size_t>(index)];
            const auto nearest = std::min_element(spawns.begin(), spawns.end(), [&](const auto* a, const auto* b) { return std::abs(turnFromAim(a)) < std::abs(turnFromAim(b)); });
            return std::abs(turnFromAim(*nearest)) < burst.degrees * Radians / 2 ? *nearest : nullptr;
        }

        const ProjectileRecord* BurstSpawnOf(std::span<const ProjectileRecord> ring, std::uint8_t shooter, float at, const Vector& aim, int index, const Burst& burst) {
            return burst.degrees > 0 ? FannedSpawnOf(ring, shooter, at, aim, index, burst) : TurnSpawnOf(ring, shooter, at, index, burst);
        }

        constexpr std::uint8_t ExplodedSpecial = 2;

        // What ended a spawned projectile, if the ring holds it: one of the events that give a place.
        const ProjectileRecord* StopOf(std::span<const ProjectileRecord> ring, const ProjectileRecord& spawn) {
            constexpr std::uint8_t Exploded = 1, HitTimeWall = 3, HitWall = 7;
            const int instance = spawn.word >> 8;
            for (const auto& entry : Window(ring, spawn.at, spawn.at + LongestFlight)) {
                if ((entry.word >> 8) != instance || &entry == &spawn) continue;
                if (entry.type == Exploded || entry.type == ExplodedSpecial || entry.type == HitTimeWall || entry.type == HitWall) return &entry;
                if (entry.type == 0) return nullptr;
            }
            return nullptr;
        }

        // The bounces the ring holds of a spawned projectile before its stop: the server sends one (Proj_Bounce, with the
        // place and the velocity it leaves with) only when a bounce changes the velocity enough.
        std::vector<const ProjectileRecord*> BouncesOf(std::span<const ProjectileRecord> ring, const ProjectileRecord& spawn, const ProjectileRecord& stop) {
            constexpr std::uint8_t Bounce = 11;
            const int instance = spawn.word >> 8;
            std::vector<const ProjectileRecord*> bounces;
            for (const auto& entry : Window(ring, spawn.at, stop.at))
                if (entry.type == Bounce && (entry.word >> 8) == instance && &entry != &stop) bounces.push_back(&entry);
            return bounces;
        }

        // A bouncing projectile the ring followed, from its launch through each bounce it holds to where it went off. Between
        // them it is played out on the map, which catches the smaller bounces and where it comes to lie. Each recorded event is
        // read a little after it happened, so a bounce happens where the path before it passes nearest its place, no later than
        // it was read; the stop, likewise, unless the path only reaches it long before, when it lay there until its fuse set it
        // off at the moment it was read. The game's own land timer sets it off before word of that comes. `ahead` as in EndNear.
        Flight Followed(const Position& start, const Vector& velocity, std::span<const ProjectileRecord* const> bounces, const ProjectileRecord& stop, const Ballistics& ballistics, float launchAt, const Collision* world, const PlayerAt& playerAt, float ahead = 0) {
            constexpr float Step = 1.0f / 240, TimerReadLate = 0.15f;
            const float stopRead = stop.at - launchAt;
            // One that sticks to the map bounces off players, shields and the walls in shut gates alone, as Kinessa's mine
            // (TgProj_OppressorMine.ShouldHitBounce), and the drawn map has none of them.
            if (ballistics.bounces == 0) world = nullptr;
            Ballistics between = ballistics;
            between.bounces = -1;
            between.range = 0;
            // Only watched for here.
            between.restSeconds = ballistics.restSeconds > 0 && ballistics.fuseSeconds <= 0 ? LongestFlight : 0;
            between.fuseSeconds = 0;
            Flight flight;
            float from = 0;
            Position at = start;
            Vector moving = velocity;
            const auto land = [&](float when) {
                // Its timer would have set it off sooner than it went off: that was no floor.
                if (stopRead - when > ballistics.restSeconds + TimerReadLate) return;
                flight.landed = when;
                between.restSeconds = 0;
                between.gravity *= ballistics.landedGravity;
            };
            // Follows from the last recorded state, whose leg comes first, toward a recorded place read at a moment, up to when
            // it got nearest that place or, where it may have lain there, up to the moment read. Gives that end.
            bool lay = false;
            const auto follow = [&](const Position& place, float readAt, bool mayLie) {
                readAt = (std::max)(readAt, from);
                const Flight piece = Simulate(at, moving, between, launchAt + from, world, {}, playerAt);
                float nearest = from;
                double nearestDistance = 1e30;
                for (float t = from; t <= readAt; t += Step) {
                    const double distance = Length(Minus(StateAt(piece, t - from).at, place));
                    if (distance < nearestDistance) {
                        nearestDistance = distance;
                        nearest = t;
                    }
                }
                lay = mayLie && readAt - nearest > LayUntilRead + ahead;
                const float until = lay ? readAt : nearest;
                for (Leg leg : piece.legs) {
                    if (leg.start > 0 && leg.start + from >= until) break;
                    leg.bounced |= leg.start == 0 && !flight.legs.empty();
                    leg.start += from;
                    flight.legs.push_back(leg);
                }
                if (piece.landed >= 0 && from + piece.landed < until) land(from + piece.landed);
                return until;
            };

            for (const ProjectileRecord* bounce : bounces) {
                constexpr float SameBounce = 0.05f;
                // The drawn surface may lie a few units before the game's.
                constexpr double OffSurface = 8;
                const Position place{bounce->x, bounce->y, bounce->z};
                const float until = follow(place, bounce->at - launchAt, false);
                while (flight.legs.size() > 1 && flight.legs.back().bounced && flight.legs.back().start > (std::max)(from, until - SameBounce))
                    flight.legs.pop_back();
                const Leg& last = flight.legs.back();
                const Vector before = StateOnLeg(last, until - last.start).velocity;
                if (between.restSeconds > 0 && before[2] < 0 && bounce->vz > 0) land(until);
                if (ballistics.bouncedGravity != 0) between.gravity = ballistics.bouncedGravity;
                from = until;
                moving = {bounce->vx, bounce->vy, bounce->vz};
                const Vector turned{moving[0] - before[0], moving[1] - before[1], moving[2] - before[2]};
                at = Along(place, turned, OffSurface / (std::max)(Length(turned), 1.0));
            }
            const Position recorded{stop.x, stop.y, stop.z};
            flight.ends = follow(recorded, stopRead, true);
            if (flight.landed >= 0) flight.ends = (std::min)(flight.ends, flight.landed + ballistics.restSeconds);
            std::erase_if(flight.legs, [&flight](const Leg& leg) { return leg.start > flight.ends; });
            flight.stop = recorded;
            flight.end = lay ? End::Rest : End::World;
            flight.recorded = true;
            const State last = StateAt(flight, flight.ends);
            const double speed = Length(last.velocity);
            if (speed > 1e-6) flight.normal = {static_cast<float>(-last.velocity[0] / speed), static_cast<float>(-last.velocity[1] / speed), static_cast<float>(-last.velocity[2] / speed)};
            return flight;
        }

        struct Body {
            Position at;
            double yaw = 0; // In degrees.
        };

        std::optional<Body> BodyOnTrack(std::span<const TrackRecord> points, float when) {
            const auto after = std::upper_bound(points.begin(), points.end(), when, [](float time, const TrackRecord& point) { return time < point.at; });
            if (after == points.begin() || after == points.end()) return std::nullopt;
            const TrackRecord& later = *after;
            const TrackRecord& earlier = *std::prev(after);
            if (later.at - earlier.at > LongestTrackGap) return std::nullopt;
            const float mix = (when - earlier.at) / (std::max)(0.001f, later.at - earlier.at);
            const Position at{earlier.x + (later.x - earlier.x) * mix, earlier.y + (later.y - earlier.y) * mix, earlier.z + (later.z - earlier.z) * mix};
            return Body{at, earlier.yaw + std::remainder(static_cast<double>(later.yaw - earlier.yaw), 360.0) * mix};
        }

        std::optional<Position> PlayerOnTrack(std::span<const TrackRecord> points, float when) {
            const auto body = BodyOnTrack(points, when);
            return body ? std::optional(body->at) : std::nullopt;
        }

        std::span<const DeployableRecord> Listed(const Streams& streams, const ListIndexRecord& list) {
            return ListAt(streams.DeployableIndex().View(), streams.Deployables().View(), list.at);
        }

        // Since when the recording's lists name a deployable that this one of them names.
        float ListedSince(const Streams& streams, const ListIndexRecord& list, std::int32_t id) {
            const auto names = [&](const ListIndexRecord& each) { return std::ranges::any_of(Listed(streams, each), [id](const DeployableRecord& entry) { return entry.id == id; }); };
            const auto index = streams.DeployableIndex().View();
            const ListIndexRecord* first = LastAt(index, list.at);
            while (first != index.data() && names(*(first - 1)))
                --first;
            return first->at;
        }

        // When a player next pressed a slot's key after one moment, no later than another.
        std::optional<float> NextPress(const Streams& streams, std::uint8_t player, std::uint8_t slot, float after, float until) {
            for (const FlashRecord& event : Window(streams.Flash().View(), after, until))
                if (event.at > after && event.player == player && event.slot == slot && event.code == static_cast<std::uint8_t>(EventCode::Start)) return event.at;
            return std::nullopt;
        }

        // Where the recording has what a bomb became, and from when on it is there to be drawn.
        struct Stuck {
            Position at;
            float since = 0;
        };

        // Of the deployables its shooter's bombs became, the one that came about when this flight passed there, and before the
        // press that set it off. `free` is the flight followed through the map, `struck` as in UntilSetOff.
        std::optional<Stuck> StuckAt(const Shot& shot, const Flight& flight, const Flight& free, float launchAt, const std::optional<float>& pressed, int struck) {
            constexpr float Early = 0.15f;
            constexpr float Late = 0.75f;
            const double off = struck >= 0 ? 300 : 100; // One on a player goes along with them before it is listed.
            const Streams& streams = *shot.streams;
            for (const ListIndexRecord& list : Window(streams.DeployableIndex().View(), launchAt, launchAt + free.ends + Late))
                for (const DeployableRecord& entry : Listed(streams, list)) {
                    if (entry.type != shot.ballistics.becomes || entry.owner != shot.shooter || entry.flags & DeployableDestroyed) continue;
                    const PieceRecord* actor = ActorOf(streams, entry.id, list.at);
                    const float since = actor ? actor->bornAt : ListedSince(streams, list, entry.id);
                    if (pressed && since > *pressed + (actor ? 0 : Late)) continue;
                    const float came = (std::min)(since, list.at);
                    const Position at{entry.x, entry.y, entry.z};
                    const float passes = NearestMoment(free, at, free.ends);
                    if (came < launchAt + passes - Early || came > launchAt + passes + Late) continue;
                    const Position expected = flight.recorded && struck < 0 ? flight.stop : StateAt(free, passes).at;
                    if (Length(Minus(expected, at)) <= off) return Stuck{at, since};
                }
            return std::nullopt;
        }

        // Where on a body as it is drawn something came to stick to it. The recording has the server's place, where the body
        // was up to its shooter's latency earlier.
        Position OnBody(const Position& recorded, const Vector& way, const Position& body) {
            constexpr double Around = 300;
            const double share = Around / (std::max)(Length(way), 1e-6);
            const Position before = Along(recorded, way, -share), after = Along(recorded, way, share);
            if (const auto enters = EnterCylinder(before, after, body)) return Lerp(before, after, enters->fraction);
            const Vector off = Minus(recorded, body);
            const double inside = (std::min)(PawnRadius / (std::max)(std::hypot(off[0], off[1]), 1e-6), 1.0);
            return {body.x + off[0] * inside, body.y + off[1] * inside, body.z + std::clamp(off[2], -PawnHalfHeight, PawnHalfHeight)};
        }

        // Leaves what was thrown where it stuck until a later moment of its flight: on the body of the player of the stream slot
        // `struck`, which takes it along and turns it, -1 for none.
        void StayUntil(Flight& flight, float until, const Shot& shot, float launchAt, int struck) {
            constexpr float Step = 0.1f;
            constexpr double Radians = 0.017453292519943295;
            if (until <= flight.ends) return;
            const auto points = struck >= 0 ? shot.streams->Of(struck).tracks.View() : std::span<const TrackRecord>();
            const auto body = BodyOnTrack(points, launchAt + flight.ends);
            const Vector off = body ? Minus(flight.stop, body->at) : Vector{};
            const int steps = body ? static_cast<int>(std::ceil((until - flight.ends) / Step)) : 1;
            const float seconds = (until - flight.ends) / static_cast<float>(steps);
            for (int step = 0; step < steps; ++step) {
                Leg lying{flight.ends, flight.stop};
                if (const auto later = body ? BodyOnTrack(points, launchAt + flight.ends + seconds) : std::nullopt) {
                    const double turn = (later->yaw - body->yaw) * Radians, c = std::cos(turn), s = std::sin(turn);
                    const Position next{later->at.x + off[0] * c - off[1] * s, later->at.y + off[0] * s + off[1] * c, later->at.z + off[2]};
                    const Vector gone = Minus(next, flight.stop);
                    lying.velocity = {gone[0] / seconds, gone[1] / seconds, gone[2] / seconds};
                    flight.stop = next;
                }
                flight.legs.push_back(lying);
                flight.ends += seconds;
            }
            flight.ends = until;
        }

        // A bomb (Ballistics::becomes) whose flight is worked out to where it stuck, from there on: until its place in the
        // recording's lists takes over, or until it goes off with no list of it in between. One the server set off in the air ends
        // there. `struck` is the stream slot of the player it is on, -1 for none.
        Flight UntilSetOff(const Shot& shot, Flight flight, const Flight& free, float launchAt, const std::optional<float>& pressed, int struck) {
            // The lists are half a second apart: one that lay longer is in them.
            constexpr float MissedByLists = 0.75f;
            // Its owner's own game sets off one in the air at the press itself, before the server's word of that and wherever the
            // server's bomb had got to by then.
            const float inAir = (std::max)(pressed.value_or(FLT_MAX) - shot.lead - launchAt, 0.0f);
            const bool inOwnGame = shot.recorders && inAir < flight.ends;
            if (flight.detonated && !inOwnGame) return flight;
            if (const auto stuck = inOwnGame ? std::nullopt : StuckAt(shot, flight, free, launchAt, pressed, struck)) {
                if (struck < 0) {
                    flight = free;
                    EndNear(flight, stuck->at, End::Placed, std::nullopt);
                }
                flight.end = End::Placed;
                flight.landed = flight.ends;
                StayUntil(flight, stuck->since - launchAt, shot, launchAt, struck);
                return flight;
            }
            if (inOwnGame || (!flight.recorded && inAir < flight.ends)) {
                EndAt(flight, inAir, StateAt(flight, inAir).at, End::Range);
                flight.detonated = true;
                return flight;
            }
            if (flight.end == End::Range) return flight;

            flight.landed = flight.ends;
            const float setOff = pressed.value_or(FLT_MAX) - launchAt;
            const float listedBy = flight.ends + MissedByLists;
            // A shield, as Makoa's dome, sets it off as it lands: the recording has it stop there, and never lying there.
            const bool onShield = flight.recorded && struck < 0 && setOff > listedBy && shot.recordedUntil > launchAt + listedBy;
            if (setOff > listedBy && !onShield) {
                flight.end = End::Placed;
                return flight;
            }
            if (!onShield) StayUntil(flight, setOff, shot, launchAt, struck);
            flight.detonated = true;
            return flight;
        }

        // When the recording has it fired. Null for one it doesn't hold.
        std::optional<float> FiredAt(const Shot& shot) {
            if (!shot.streams) return std::nullopt;
            const auto at = [&shot](const auto& records) { return shot.index < records.size() ? std::optional(records[shot.index].at) : std::nullopt; };
            if (shot.shooter == NoStreamPlayer) return at(shot.streams->Projectiles().View());
            return shot.shooter < StreamPlayers ? at(shot.streams->Of(shot.shooter).shots.View()) : std::nullopt;
        }

        Flight WorkSpawned(const Shot& shot, const Collision* world) {
            const auto ring = shot.streams->Projectiles().View();
            const ProjectileRecord& spawn = ring[shot.index];
            const Position start{spawn.x, spawn.y, spawn.z};
            const Vector velocity{spawn.vx, spawn.vy, spawn.vz};
            Ballistics ballistics = shot.ballistics;
            ballistics.gravity = GravityAt(ballistics, Length(velocity));
            const ProjectileRecord* stop = StopOf(ring, spawn);
            if (!stop) return Simulate(start, velocity, ballistics, spawn.at, world, {}, {});
            const auto bounces = BouncesOf(ring, spawn, *stop);
            if (ballistics.bounces != 0 || !bounces.empty()) return Followed(start, velocity, bounces, *stop, ballistics, spawn.at, world, {});
            Flight flight = Simulate(start, velocity, ballistics, spawn.at, nullptr, {}, {});
            EndNear(flight, {stop->x, stop->y, stop->z}, stop->player < StreamPlayers ? End::Player : End::World, stop->at - spawn.at);
            flight.struck = stop->player;
            flight.detonated = stop->type == ExplodedSpecial;
            return flight;
        }

        Flight Work(const Shot& shot, const Collision* world) {
            if (shot.shooter == NoStreamPlayer) {
                const ProjectileRecord& spawn = shot.streams->Projectiles().View()[shot.index];
                Flight flight = WorkSpawned(shot, world);
                flight.projectile = SpawnedProjectileOf(spawn);
                flight.radius = spawn.generic1;
                return flight;
            }
            const PlayerStreams& own = shot.streams->Of(shot.shooter);
            const ShotRecord& record = own.shots.View()[shot.index];
            Vector aim = Minus(shot.aimEnd, shot.start);
            const double reach = (std::max)(Length(aim), 1e-6);
            aim = {aim[0] / reach, aim[1] / reach, aim[2] / reach};
            Ballistics ballistics = shot.ballistics;
            if (ballistics.range <= 0) ballistics.range = static_cast<float>(reach);
            Position start = shot.start;
            Vector velocity{aim[0] * ballistics.speed, aim[1] * ballistics.speed, aim[2] * ballistics.speed + ballistics.tossZ};
            const float recordedAt = record.at + static_cast<float>(shot.burstIndex) * shot.burst.secondsApart;
            const float shownAt = recordedAt - shot.lead;
            float launchAt = shownAt, ahead = shot.lead;
            const auto ring = shot.streams->Projectiles().View();
            const ProjectileRecord* spawn = shot.burst.count > 1 ? BurstSpawnOf(ring, shot.shooter, record.at, aim, shot.burstIndex, shot.burst) : SpawnOf(ring, shot.shooter, record.at, velocity, ballistics);
            if (spawn && shot.burst.count <= 1) spawn = InFiringOrder(ring, own.shots.View(), shot.index, shot.shooter, *spawn, velocity, ballistics.gravity);
            if (spawn) {
                velocity = {spawn->vx, spawn->vy, spawn->vz};
                ballistics.gravity = GravityAt(ballistics, Length(velocity));
            }
            // The recorder's own game had already thrown theirs when the server's word of it came.
            if (spawn && !(shot.recorders && !ballistics.serverFirst)) {
                // It came with its shot, but the ring holds when it was read, up to this long after.
                constexpr float ReadsApart = 0.0625f;
                start = {spawn->x, spawn->y, spawn->z};
                launchAt = std::clamp(recordedAt, spawn->at - ReadsApart, spawn->at);
                ahead = 0;
            }
            // From the spawn's moment to the shot's.
            const auto spawned = [&](Flight flight) {
                if (!spawn) return flight;
                const float waits = launchAt - shownAt;
                for (Leg& leg : flight.legs)
                    leg.start += waits;
                if (flight.landed >= 0) flight.landed += waits;
                flight.ends = (std::max)(flight.ends + waits, 0.0f);
                flight.shows = (std::max)(waits, 0.0f);
                flight.projectile = SpawnedProjectileOf(*spawn);
                if ((spawn->fireMode & 0xffff) == ballistics.mode) flight.radius = spawn->generic1;
                if (!shot.asSent) LeaveWeapon(flight, shot.start);
                return flight;
            };

            // With hits recorded, the recording says who was hit, and no player is traced.
            const auto combat = shot.streams->Combat().View();
            std::vector<int> targets;
            if (combat.empty())
                for (std::size_t slot = 0; slot < shot.teams.size(); ++slot)
                    if (slot != shot.shooter && shot.teams[slot] >= 0 && shot.teams[slot] != shot.teams[shot.shooter]) targets.push_back(static_cast<int>(slot));
            const auto playerAt = [&shot](int target, float when) { return PlayerOnTrack(shot.streams->Of(target).tracks.View(), when); };

            const auto pressed = ballistics.becomes ? NextPress(*shot.streams, shot.shooter, ballistics.setOffBySlot, record.at, record.at + 2 * LongestFlight) : std::nullopt;
            const auto stopped = [&](Flight flight, int struck) {
                if (ballistics.sticksFor > 0 && flight.end != End::Range) {
                    flight.landed = flight.ends;
                    if (const auto body = struck >= 0 ? playerAt(struck, launchAt + flight.ends) : std::nullopt) flight.stop = OnBody(flight.stop, StateAt(flight, flight.ends).velocity, *body);
                    StayUntil(flight, flight.ends + ballistics.sticksFor, shot, launchAt, struck);
                }
                if (!ballistics.becomes) return spawned(std::move(flight));
                const Flight free = Simulate(start, velocity, ballistics, launchAt, nullptr, {}, playerAt);
                return spawned(UntilSetOff(shot, std::move(flight), free, launchAt, pressed, struck));
            };

            if (spawn)
                if (const auto* stop = StopOf(ring, *spawn)) {
                    const auto bounces = BouncesOf(ring, *spawn, *stop);
                    if (ballistics.bounces != 0 || !bounces.empty()) return spawned(Followed(start, velocity, bounces, *stop, ballistics, launchAt, world, playerAt, ahead));
                    const Position recorded{stop->x, stop->y, stop->z};
                    float read = stop->at - launchAt;
                    // Of one that sticks the ring holds when it went off and where it stuck, unless it got to its range.
                    constexpr float ReadApart = 0.1f;
                    const bool stuck = ballistics.sticksFor > 0 && read > ballistics.sticksFor - ReadApart;
                    if (stuck) read = (std::max)(read - ballistics.sticksFor, 0.0f);
                    Flight free = Simulate(start, velocity, ballistics, launchAt, nullptr, {}, playerAt);
                    if (read <= free.ends + 0.3f + ahead) {
                        const bool onPlayer = stop->player < StreamPlayers;
                        EndNear(free, recorded, onPlayer ? End::Player : End::World, read, ahead);
                        free.struck = stop->player;
                        free.detonated = stop->type == ExplodedSpecial;
                        if (ballistics.becomes && free.detonated) free.end = End::Range; // Set off in the air.
                        if (stuck || ballistics.becomes) return stopped(std::move(free), onPlayer ? stop->player : -1);
                        return spawned(std::move(free));
                    }
                }
            if (!combat.empty() && ballistics.stopsAtPlayers) {
                // A hit this close to the path was the projectile itself, not the edge of an explosion.
                constexpr double DirectHit = 150;
                constexpr float Late = 0.35f;
                Flight free = Simulate(start, velocity, ballistics, launchAt, nullptr, {}, playerAt);
                // One that sticks hits as it does so and again as it goes off.
                const float within = (ballistics.sticksFor > 0 ? (std::min)(free.ends + Late, ballistics.sticksFor) : free.ends + Late) + ahead;
                for (const auto& hit : Window(combat, launchAt, launchAt + within)) {
                    if (pressed && hit.at >= *pressed) break; // By the bomb's own blast.
                    if (hit.code != static_cast<std::uint8_t>(EventCode::Hit) || hit.source != shot.shooter || (record.device && hit.device && hit.device != record.device)) continue;
                    Position where{hit.x, hit.y, hit.z};
                    if (where.x == 0 && where.y == 0 && where.z == 0) {
                        const auto victim = hit.target < StreamPlayers ? PlayerOnTrack(shot.streams->Of(hit.target).tracks.View(), hit.at) : std::nullopt;
                        if (!victim) continue;
                        where = *victim;
                    }
                    if (DistanceToPath(free, where) > DirectHit) continue;
                    // Along the path with no map: its drawn surfaces can stand in the way where the game's collision doesn't.
                    EndNear(free, where, End::Player, spawn ? std::optional(hit.at - launchAt) : std::nullopt, ahead);
                    free.struck = hit.target;
                    return stopped(std::move(free), hit.target < StreamPlayers ? hit.target : -1);
                }
            }
            return stopped(Simulate(start, velocity, ballistics, launchAt, world, targets, playerAt), -1);
        }

        // Of one map: what is drawn, and what stops the camera behind a player.
        struct MapCollision {
            std::shared_ptr<const Collision> drawn;
            std::shared_ptr<const CameraWalls> camera;
        };

        class Service {
        public:
            void UseMap(const std::string& map, std::function<MapCollision()> build) {
                std::scoped_lock lock(mutex_);
                if (map == map_ && status_ != WorldStatus::None) return;
                map_ = map;
                world_ = {};
                status_ = WorldStatus::Building;
                const unsigned generation = ++mapGeneration_;
                GameFiles::RunAside([this, build = std::move(build), generation] {
                    MapCollision built;
                    try {
                        built = build();
                    } catch (const std::exception&) {
                    }
                    std::scoped_lock lock(mutex_);
                    if (generation != mapGeneration_) return;
                    world_ = std::move(built);
                    status_ = WorldStatus::Ready;
                });
            }
            WorldStatus World() {
                std::scoped_lock lock(mutex_);
                return status_;
            }

            MapCollision WorldCollision() {
                std::scoped_lock lock(mutex_);
                return world_;
            }

            std::shared_ptr<const Flight> Find(const Shot& shot) {
                const std::optional<float> firedAt = FiredAt(shot);
                if (!firedAt) return nullptr;
                std::scoped_lock lock(mutex_);
                const Key key{shot.streams.get(), shot.shooter, shot.index, shot.burstIndex, shot.asSent};
                auto& entry = entries_[key];
                if (entry.streams.expired() && entry.flight) entry = {};
                if (entry.working) return entry.flight;
                bool wanted = !entry.flight;
                if (entry.flight) {
                    // Hits, players' paths and lists after the shot arrive as a live recording grows.
                    constexpr float Margin = 1, Step = 0.25f;
                    wanted = *firedAt + entry.flight->ends + Margin > entry.coveredUntil && shot.recordedUntil >= entry.coveredUntil + Step;
                }
                // While the map is still on its way, a moment's wait beats a path through walls.
                if (!wanted || status_ != WorldStatus::Ready) return entry.flight;
                entry.working = true;
                entry.streams = shot.streams;
                if (++asked_ % 512 == 0) std::erase_if(entries_, [](const auto& each) { return each.second.streams.expired() && !each.second.working; });
                GameFiles::RunAside([this, shot, key, world = world_.drawn, generation = generation_] {
                    // A shot whose path can't be worked out keeps the one it had, and is still marked done.
                    std::shared_ptr<const Flight> flight;
                    try {
                        flight = std::make_shared<const Flight>(Work(shot, world.get()));
                    } catch (...) {
                    }
                    std::scoped_lock lock(mutex_);
                    if (generation != generation_) return;
                    auto& done = entries_[key];
                    if (flight) done.flight = std::move(flight);
                    done.coveredUntil = shot.recordedUntil;
                    done.working = false;
                });
                return entry.flight;
            }

            void Release() {
                struct Retired {
                    decltype(entries_) entries;
                    MapCollision world;
                };
                auto retired = std::make_shared<Retired>();
                {
                    std::scoped_lock lock(mutex_);
                    ++generation_;
                    ++mapGeneration_;
                    retired->entries.swap(entries_);
                    std::swap(retired->world, world_);
                    map_.clear();
                    status_ = WorldStatus::None;
                }
                GameFiles::FreeInBackground(std::move(retired));
            }

        private:
            std::mutex mutex_;
            std::map<Key, Entry> entries_;
            MapCollision world_;
            std::string map_;
            WorldStatus status_ = WorldStatus::None;
            unsigned generation_ = 0, mapGeneration_ = 0;
            std::size_t asked_ = 0;
        };

        // Never destroyed: waiting jobs point at it.
        Service& Instance() {
            static Service* service = new Service;
            return *service;
        }
    } // namespace

    State StateAt(const Flight& flight, float since) {
        since = std::clamp(since, 0.0f, flight.ends);
        const auto leg = std::upper_bound(flight.legs.begin(), flight.legs.end(), since, [](float time, const Leg& each) { return time < each.start; });
        const Leg& current = leg == flight.legs.begin() ? flight.legs.front() : *std::prev(leg);
        return StateOnLeg(current, since - current.start);
    }

    namespace {
        std::uint64_t NextCollision() {
            static std::atomic<std::uint64_t> last = 0;
            return ++last;
        }

        // What a map was asked along a way, as most of what a picture asks the ones before it asked as well: for particles
        // that lie still, shadows and the dead.
        struct Asked {
            std::uint64_t collision = 0; // 0: nothing yet.
            Position from, to;
            std::array<double, 3> halfSizes{};
            std::uint32_t stops = 0;

            bool operator==(const Asked&) const = default;
        };

        template<class Find>
        std::optional<Collision::Hit> KeptHit(const Asked& asked, const Find& find) {
            struct Answer {
                Asked asked;
                std::optional<Collision::Hit> hit;
            };
            constexpr std::size_t Kept = 1024;
            thread_local std::vector<Answer> answers(Kept);
            std::uint64_t hash = asked.stops;
            for (const double each : {asked.from.x, asked.from.y, asked.from.z, asked.to.x, asked.to.y, asked.to.z}) {
                hash = (hash ^ std::bit_cast<std::uint64_t>(each)) * 0x9e3779b97f4a7c15u;
                hash ^= hash >> 32;
            }
            Answer& answer = answers[hash % Kept];
            if (answer.asked != asked) answer = {asked, find()};
            return answer.hit;
        }
    } // namespace

    Collision::Triangle::Triangle(const std::array<float, 9>& corners, std::uint32_t what) : stops(what) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            corner[axis] = corners[axis];
            edge1[axis] = corners[3 + axis] - corners[axis];
            edge2[axis] = corners[6 + axis] - corners[axis];
        }
    }

    Collision::Collision(std::vector<Triangle> triangles) : id_(NextCollision()), triangles_(std::move(triangles)) {
        constexpr std::uint32_t LeafSize = 4;
        // Three times its middle.
        const auto center = [](const Triangle& triangle, int axis) { return triangle.corner[axis] * 3 + triangle.edge1[axis] + triangle.edge2[axis]; };
        nodes_.push_back({});
        struct Pending {
            std::uint32_t node, begin, end;
        };

        std::vector<Pending> stack{{0, 0, static_cast<std::uint32_t>(triangles_.size())}};
        while (!stack.empty()) {
            const Pending job = stack.back();
            stack.pop_back();
            Node node{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
            float centerLow[3] = {1e30f, 1e30f, 1e30f}, centerHigh[3] = {-1e30f, -1e30f, -1e30f};
            for (std::uint32_t i = job.begin; i < job.end; ++i) {
                const Triangle& triangle = triangles_[i];
                for (int axis = 0; axis < 3; ++axis) {
                    const float corner = triangle.corner[axis], edge1 = triangle.edge1[axis], edge2 = triangle.edge2[axis];
                    const float middle = center(triangle, axis);
                    node.low[axis] = (std::min)(node.low[axis], corner + (std::min)(0.0f, (std::min)(edge1, edge2)));
                    node.high[axis] = (std::max)(node.high[axis], corner + (std::max)(0.0f, (std::max)(edge1, edge2)));
                    centerLow[axis] = (std::min)(centerLow[axis], middle);
                    centerHigh[axis] = (std::max)(centerHigh[axis], middle);
                }
            }

            int axis = 0;
            for (int each = 1; each < 3; ++each)
                if (centerHigh[each] - centerLow[each] > centerHigh[axis] - centerLow[axis]) axis = each;
            if (job.end - job.begin <= LeafSize || centerHigh[axis] - centerLow[axis] <= 0) {
                node.first = job.begin;
                node.count = job.end - job.begin;
                nodes_[job.node] = node;
                continue;
            }
            const std::uint32_t middle = job.begin + (job.end - job.begin) / 2;
            std::nth_element(triangles_.begin() + job.begin, triangles_.begin() + middle, triangles_.begin() + job.end, [&](const Triangle& a, const Triangle& b) { return center(a, axis) < center(b, axis); });
            node.first = static_cast<std::uint32_t>(nodes_.size());
            node.count = 0;
            nodes_[job.node] = node;
            nodes_.push_back({});
            nodes_.push_back({});
            stack.push_back({node.first, job.begin, middle});
            stack.push_back({node.first + 1, middle, job.end});
        }

        nodes_.shrink_to_fit();
    }

    std::size_t Collision::Bytes() const {
        return nodes_.capacity() * sizeof(Node) + triangles_.capacity() * sizeof(Triangle);
    }

    template<typename Visit>
    void Collision::Walk(const float (&origin)[3], const float (&direction)[3], const float (&reach)[3], const float& nearest, Visit&& visit) const {
        if (nodes_.empty() || triangles_.empty()) return;
        float inverse[3];
        for (int axis = 0; axis < 3; ++axis)
            inverse[axis] = direction[axis] != 0 ? 1 / direction[axis] : 1e30f;
        const auto enters = [&](const Node& node, float limit) {
            float low = 0, high = limit;
            for (int axis = 0; axis < 3; ++axis) {
                float a = (node.low[axis] - reach[axis] - origin[axis]) * inverse[axis], b = (node.high[axis] + reach[axis] - origin[axis]) * inverse[axis];
                if (a > b) std::swap(a, b);
                low = (std::max)(low, a);
                high = (std::min)(high, b);
            }
            return low <= high ? low : -1.0f;
        };

        std::uint32_t stack[64];
        int depth = 0;
        if (enters(nodes_[0], nearest) < 0) return;
        stack[depth++] = 0;
        while (depth) {
            const Node& node = nodes_[stack[--depth]];
            if (node.count) {
                for (std::uint32_t i = node.first; i < node.first + node.count; ++i)
                    visit(triangles_[i]);
                continue;
            }
            const float a = enters(nodes_[node.first], nearest), b = enters(nodes_[node.first + 1], nearest);
            // The nearer child goes on top, so it is searched first.
            const auto push = [&](std::uint32_t index) {
                if (depth < 64) stack[depth++] = index;
            };

            if (a >= 0 && b >= 0) {
                push(a <= b ? node.first + 1 : node.first);
                push(a <= b ? node.first : node.first + 1);
            } else if (a >= 0) {
                push(node.first);
            } else if (b >= 0) {
                push(node.first + 1);
            }
        }
    }

    std::optional<Collision::Hit> Collision::Trace(const Position& from, const Position& to, Stops what) const {
        return KeptHit({id_, from, to, {}, what}, [&] { return FindTrace(from, to, what); });
    }

    std::optional<Collision::Hit> Collision::FindTrace(const Position& from, const Position& to, Stops what) const {
        const float origin[3] = {static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)};
        const float direction[3] = {static_cast<float>(to.x - from.x), static_cast<float>(to.y - from.y), static_cast<float>(to.z - from.z)};
        float nearest = 1;
        const Triangle* nearestTriangle = nullptr;
        Walk(origin, direction, {0, 0, 0}, nearest, [&](const Triangle& t) {
            if (!(t.stops & what)) return;
            const float p[3] = {direction[1] * t.edge2[2] - direction[2] * t.edge2[1], direction[2] * t.edge2[0] - direction[0] * t.edge2[2], direction[0] * t.edge2[1] - direction[1] * t.edge2[0]};
            const float determinant = t.edge1[0] * p[0] + t.edge1[1] * p[1] + t.edge1[2] * p[2];
            if (std::abs(determinant) < 1e-12f) return;
            const float inverseDeterminant = 1 / determinant;
            const float s[3] = {origin[0] - t.corner[0], origin[1] - t.corner[1], origin[2] - t.corner[2]};
            const float u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) * inverseDeterminant;
            if (u < 0 || u > 1) return;
            const float q[3] = {s[1] * t.edge1[2] - s[2] * t.edge1[1], s[2] * t.edge1[0] - s[0] * t.edge1[2], s[0] * t.edge1[1] - s[1] * t.edge1[0]};
            const float v = (direction[0] * q[0] + direction[1] * q[1] + direction[2] * q[2]) * inverseDeterminant;
            if (v < 0 || u + v > 1) return;
            const float hit = (t.edge2[0] * q[0] + t.edge2[1] * q[1] + t.edge2[2] * q[2]) * inverseDeterminant;
            if (hit >= 0 && hit < nearest) {
                nearest = hit;
                nearestTriangle = &t;
            }
        });

        if (!nearestTriangle) return std::nullopt;
        const Triangle& t = *nearestTriangle;
        Vector normal{t.edge1[1] * t.edge2[2] - t.edge1[2] * t.edge2[1], t.edge1[2] * t.edge2[0] - t.edge1[0] * t.edge2[2], t.edge1[0] * t.edge2[1] - t.edge1[1] * t.edge2[0]};
        const double length = (std::max)(Length(normal), 1e-12);
        // Facing back the way the shot came, whichever way the triangle winds.
        const double facing = Dot(normal, {direction[0], direction[1], direction[2]}) > 0 ? -1 : 1;
        return Hit{nearest, {static_cast<float>(normal[0] / length * facing), static_cast<float>(normal[1] / length * facing), static_cast<float>(normal[2] / length * facing)}};
    }

    double Collision::SweepBox(const Position& from, const Position& to, double halfSize) const {
        const auto hit = SweepBox(from, to, {halfSize, halfSize, halfSize});
        return hit ? hit->fraction : 1;
    }

    std::optional<Collision::Hit> Collision::SweepBox(const Position& from, const Position& to, const std::array<double, 3>& halfSizes) const {
        return KeptHit({id_, from, to, halfSizes}, [&] { return FindSweep(from, to, halfSizes); });
    }

    std::optional<Collision::Hit> Collision::FindSweep(const Position& from, const Position& to, const std::array<double, 3>& halfSizes) const {
        const float origin[3] = {static_cast<float>(from.x), static_cast<float>(from.y), static_cast<float>(from.z)};
        const float direction[3] = {static_cast<float>(to.x - from.x), static_cast<float>(to.y - from.y), static_cast<float>(to.z - from.z)};
        const float grown[3] = {static_cast<float>(halfSizes[0]), static_cast<float>(halfSizes[1]), static_cast<float>(halfSizes[2])};
        const Vector way = Minus(to, from);
        float nearest = 1;
        Vector touched{};
        // Box and triangle touch while they overlap along every axis that could part them, so the last to overlap is the one
        // they meet along.
        Walk(origin, direction, grown, nearest, [&](const Triangle& t) {
            if (!(t.stops & Shots)) return;
            const Vector corner{t.corner[0] - from.x, t.corner[1] - from.y, t.corner[2] - from.z};
            const Vector edge1{t.edge1[0], t.edge1[1], t.edge1[2]}, edge2{t.edge2[0], t.edge2[1], t.edge2[2]}, edge3 = {edge2[0] - edge1[0], edge2[1] - edge1[1], edge2[2] - edge1[2]};
            double enter = 0, leave = nearest;
            Vector along{};
            const auto overlaps = [&](const Vector& axis) {
                const double reach = halfSizes[0] * std::abs(axis[0]) + halfSizes[1] * std::abs(axis[1]) + halfSizes[2] * std::abs(axis[2]);
                const double at = Dot(corner, axis), first = Dot(edge1, axis), second = Dot(edge2, axis), speed = Dot(way, axis);
                const double low = at + (std::min)({0.0, first, second}) - reach, high = at + (std::max)({0.0, first, second}) + reach;
                if (std::abs(speed) < 1e-9) return low <= 0 && high >= 0;
                if (const double enters = (std::min)(low / speed, high / speed); enters > enter) {
                    enter = enters;
                    along = axis;
                }
                leave = (std::min)(leave, (std::max)(low / speed, high / speed));
                return enter <= leave;
            };
            if (!overlaps(Cross(edge1, edge2))) return;
            for (const Vector& side : {Vector{1, 0, 0}, Vector{0, 1, 0}, Vector{0, 0, 1}})
                if (!overlaps(side) || !overlaps(Cross(side, edge1)) || !overlaps(Cross(side, edge2)) || !overlaps(Cross(side, edge3))) return;
            if (enter <= 0) return;
            nearest = static_cast<float>(enter);
            touched = along;
        });

        const double length = Length(touched);
        if (length <= 0) return std::nullopt;
        const double facing = (Dot(touched, way) > 0 ? -1 : 1) / length;
        return Hit{nearest, {static_cast<float>(touched[0] * facing), static_cast<float>(touched[1] * facing), static_cast<float>(touched[2] * facing)}};
    }

    std::shared_ptr<const Collision> CollisionOf(const MapLook::Scene& scene) {
        // Leaves are drawn from both sides, and shots go through them.
        const auto solid = [&scene](const MapLook::Draw& draw) {
            if (draw.material < 0 || static_cast<std::size_t>(draw.material) >= scene.materials.size()) return false;
            const auto& material = scene.materials[draw.material];
            return material.blend == MapLook::Blend::Opaque && !material.twoSided;
        };

        const auto stops = [&solid](const MapLook::Draw& draw) -> std::uint32_t { return (solid(draw) ? Collision::Shots : 0) | (draw.stopsLight ? Collision::Light : 0); };

        std::size_t count = 0;
        for (const auto& draw : scene.draws)
            if (stops(draw)) count += draw.indexCount / 3;
        std::vector<Collision::Triangle> triangles;
        triangles.reserve(count);
        for (const auto& draw : scene.draws) {
            const std::uint32_t stopped = stops(draw);
            if (!stopped) continue;
            for (std::uint32_t i = 0; i + 2 < draw.indexCount; i += 3) {
                std::array<float, 9> triangle{};
                bool inside = true;
                for (int corner = 0; corner < 3; ++corner) {
                    const std::int64_t vertex = static_cast<std::int64_t>(draw.baseVertex) + scene.indices[draw.firstIndex + i + corner];
                    if (vertex < 0 || static_cast<std::size_t>(vertex) >= scene.vertices.size()) {
                        inside = false;
                        break;
                    }
                    std::copy_n(scene.vertices[static_cast<std::size_t>(vertex)].position, 3, triangle.begin() + corner * 3);
                }
                if (inside) triangles.emplace_back(triangle, stopped);
            }
        }
        return std::make_shared<const Collision>(std::move(triangles));
    }

    std::shared_ptr<const Collision> CollisionOf(const MapScene::Scene& scene) {
        constexpr float UnitsPerMetre = 100;
        std::vector<Collision::Triangle> triangles;
        for (const auto& batch : scene.batches) {
            if (batch.image >= 0 && static_cast<std::size_t>(batch.image) < scene.images.size() && scene.images[batch.image].cutout) continue;
            for (std::uint32_t i = 0; i + 2 < batch.indexCount; i += 3) {
                std::array<float, 9> triangle{};
                for (int corner = 0; corner < 3; ++corner) {
                    // The exported map keeps engine X, puts engine Z up and engine Y across.
                    const float* p = scene.vertices[scene.indices[batch.firstIndex + i + corner]].position;
                    triangle[corner * 3] = p[0] * UnitsPerMetre;
                    triangle[corner * 3 + 1] = p[2] * UnitsPerMetre;
                    triangle[corner * 3 + 2] = p[1] * UnitsPerMetre;
                }
                triangles.emplace_back(triangle, Collision::Shots | Collision::Light);
            }
        }
        return std::make_shared<const Collision>(std::move(triangles));
    }

    Flight Simulate(const Position& from, const std::array<double, 3>& velocity, const Ballistics& ballistics, float launchAt, const Collision* world, std::span<const int> targets, const PlayerAt& playerAt) {
        // Steps short enough that a curve is followed closely and a moving player can't slip between two.
        constexpr double StepUnits = 150, ShortestStep = 1.0 / 240, LongestStep = 1.0 / 20;
        const Changes* const changes = ballistics.changes.get();
        // A leg as it flies at its start.
        const auto changed = [&](Leg leg) {
            if (!changes->speed.table.empty()) {
                const double share = ballistics.speed * changes->speed.At(leg.start / changes->lifeSeconds) / (std::max)(Length(leg.velocity), 1e-6);
                for (double& along : leg.velocity)
                    along *= share;
            }
            if (!changes->gravity.table.empty()) leg.gravity = ballistics.gravity * changes->gravity.At(leg.start);
            if (!changes->drag.table.empty()) leg.drag = changes->drag.At(leg.start);
            return leg;
        };
        Flight flight;
        float gravity = ballistics.gravity;
        flight.legs.push_back({0, from, velocity, gravity, ballistics.drag});
        if (changes) flight.legs.front() = changed(flight.legs.front());
        double t = 0;
        int bounced = 0;
        // When its own fuse or, once it has landed, its land timer sets it off. A running fuse keeps the land timer
        // from starting, as StartLandExplodeTimer does.
        const bool fused = ballistics.fuseSeconds > 0;
        double goesOff = fused ? (std::min)(static_cast<double>(ballistics.fuseSeconds), static_cast<double>(LongestFlight)) : LongestFlight;
        const auto lieUntil = [&flight](const Position& point, double until) {
            flight.legs.push_back({flight.ends, point, {}, 0});
            flight.end = End::Rest;
            flight.ends = static_cast<float>(until);
            return flight;
        };
        while (t < LongestFlight) {
            const Leg& leg = flight.legs.back();
            const State now = StateOnLeg(leg, t - leg.start);
            if (t >= goesOff) {
                flight.ends = static_cast<float>(t);
                flight.stop = now.at;
                flight.end = End::Rest;
                return flight;
            }
            const double step = std::clamp(StepUnits / (std::max)(Length(now.velocity), 1.0), ShortestStep, LongestStep);
            const double next = (std::min)(t + step, goesOff);
            const Position there = StateOnLeg(leg, next - leg.start).at;
            double first = 2;
            End what = End::Range;
            std::array<float, 3> normal{0, 0, 1};
            if (ballistics.range > 0)
                if (const auto leaves = LeaveSphere(now.at, there, from, ballistics.range)) first = *leaves;
            if (world && ballistics.hitsWorld) {
                const auto hit = ballistics.halfHeight > 0 ? world->SweepBox(now.at, there, {ballistics.halfWidth, ballistics.halfWidth, ballistics.halfHeight}) : world->Trace(now.at, there);
                if (hit && hit->fraction < first) {
                    first = hit->fraction;
                    what = End::World;
                    normal = hit->normal;
                }
            }
            const float middle = launchAt + static_cast<float>((t + next) / 2);
            for (const int target : targets)
                if (const auto center = playerAt(target, middle))
                    if (const auto hit = EnterCylinder(now.at, there, *center); hit && hit->fraction < first) {
                        first = hit->fraction;
                        what = End::Player;
                        normal = hit->normal;
                    }
            if (first > 1) {
                if (changes) flight.legs.push_back(changed({static_cast<float>(next), there, StateOnLeg(leg, next - leg.start).velocity}));
                t = next;
                continue;
            }
            const double at = t + (next - t) * first;
            const Position point = Lerp(now.at, there, first);
            flight.ends = static_cast<float>(at);
            flight.stop = point;
            flight.normal = normal;
            flight.end = what;
            if (what == End::Range) {
                // In the air, a burst faces back along the flight.
                const Vector moving = StateOnLeg(leg, at - leg.start).velocity;
                const double speed = (std::max)(Length(moving), 1e-6);
                flight.normal = {static_cast<float>(-moving[0] / speed), static_cast<float>(-moving[1] / speed), static_cast<float>(-moving[2] / speed)};
                return flight;
            }
            const bool floor = normal[2] >= FloorNormalZ;
            const bool bounces = what == End::World ? ballistics.bounces != 0 && !(floor && ballistics.stopsOnFloors) : !ballistics.stopsAtPlayers;
            if (!bounces) return flight;
            const Vector before = StateOnLeg(leg, at - leg.start).velocity;
            const Vector n{normal[0], normal[1], normal[2]};
            const double into = Dot(before, n), speed = (std::max)(Length(before), 1e-6);
            double damping = ballistics.bounceDamping;
            const bool angled = ballistics.floorDamping != std::array<float, 2>{} || ballistics.wallDamping != std::array<float, 2>{};
            if (what == End::World && angled) {
                // Each as a share of a quarter turn: 0 for a floor and for a hit straight on.
                constexpr double QuarterTurn = 1.5707963;
                const double wall = std::acos(std::clamp(std::abs(n[2]), 0.0, 1.0)) / QuarterTurn, glancing = std::acos(std::clamp(std::abs(into) / speed, 0.0, 1.0)) / QuarterTurn;
                const auto lerp = [](double a, double b, double share) { return a + (b - a) * share; };
                damping = lerp(lerp(ballistics.floorDamping[0], ballistics.floorDamping[1], glancing), lerp(ballistics.wallDamping[0], ballistics.wallDamping[1], glancing), wall);
            }
            Vector moving{};
            for (int axis = 0; axis < 3; ++axis)
                moving[axis] = before[axis] - 2 * into * n[axis];
            if (ballistics.bounceUpLimit > 0 && before[2] < 0 && moving[2] > 0) {
                moving = {moving[0] * damping, moving[1] * damping, (std::min)(moving[2], static_cast<double>(ballistics.bounceUpLimit))};
            } else {
                moving = {moving[0] * damping, moving[1] * damping, moving[2] * damping};
            }
            ++bounced;
            if (floor && ballistics.restSeconds > 0 && !fused && flight.landed < 0) {
                goesOff = (std::min)(at + ballistics.restSeconds, static_cast<double>(LongestFlight));
                flight.landed = static_cast<float>(at);
                gravity *= ballistics.landedGravity;
            }
            if (ballistics.bounces > 0 && bounced >= ballistics.bounces) return flight;
            if (bounced >= MostBounces || (floor && Length(moving) < RestSpeed)) return lieUntil(point, ballistics.restSeconds > 0 || fused ? goesOff : at);
            // Off the surface a little, so the next step doesn't find it again at once.
            flight.legs.push_back({flight.ends, Along(point, n, 1.0), moving, gravity, ballistics.drag, true});
            t = at;
        }

        flight.ends = LongestFlight;
        flight.end = End::Range;
        flight.stop = StateAt(flight, LongestFlight).at;
        return flight;
    }

    void UseMap(const std::string& map, std::shared_ptr<const MapLook::Scene> scene) {
        if (scene)
            Instance().UseMap(map, [scene = std::move(scene)] {
                const auto trianglesOf = [](const auto& corners) { return std::vector<Collision::Triangle>(corners.begin(), corners.end()); };
                auto camera = std::make_shared<CameraWalls>();
                camera->always = std::make_shared<const Collision>(trianglesOf(scene->cameraStops));
                for (const auto& wall : scene->switchedWalls)
                    camera->switched.push_back({wall.level, wall.exportIndex, wall.gate, wall.team, Collision(trianglesOf(wall.triangles))});
                return MapCollision{CollisionOf(*scene), std::move(camera)};
            });
    }

    void UseMap(const std::string& map, std::shared_ptr<const MapScene::Scene> scene) {
        if (scene)
            Instance().UseMap(map, [scene = std::move(scene)] {
                auto camera = std::make_shared<CameraWalls>();
                camera->always = CollisionOf(*scene);
                return MapCollision{camera->always, camera};
            });
    }

    WorldStatus World() {
        return Instance().World();
    }

    std::shared_ptr<const Collision> WorldCollision() {
        return Instance().WorldCollision().drawn;
    }

    std::shared_ptr<const CameraWalls> CameraCollision() {
        return Instance().WorldCollision().camera;
    }

    std::shared_ptr<const Flight> Find(const Shot& shot) {
        return Instance().Find(shot);
    }

    const PieceRecord* ActorOf(const Streams& streams, std::int32_t id, float at) {
        constexpr float ComesWithin = 2;
        const auto pieces = streams.Pieces().View();
        auto frame = PieceFrameAt(pieces, at);
        if (frame.empty()) frame = PieceFrameAfter(pieces, frame);
        for (; !frame.empty() && frame.front().at <= at + ComesWithin; frame = PieceFrameAfter(pieces, frame))
            for (const PieceRecord& piece : frame)
                if (piece.kind == static_cast<std::uint8_t>(PieceKind::Deployable) && piece.id == id) return &piece;
        return nullptr;
    }

    std::optional<float> SetOffAt(const Streams& streams, const ListIndexRecord& list, const DeployableRecord& bomb, std::uint8_t slot, float until) {
        constexpr float ListsApart = 0.5f;
        if (const PieceRecord* actor = ActorOf(streams, bomb.id, list.at)) return NextPress(streams, bomb.owner, slot, actor->bornAt, until);
        const float listed = ListedSince(streams, list, bomb.id);
        float stuck = listed - ListsApart;
        // The key that throws it can be the one that sets it off: a press before its shot is the throw's.
        for (const ShotRecord& shot : Window(streams.Of(bomb.owner).shots.View(), stuck, listed))
            if (shot.slot == slot) stuck = shot.at;
        return NextPress(streams, bomb.owner, slot, stuck, until);
    }

    void Release() {
        Instance().Release();
    }
} // namespace MatchLedger::ShotFlight
