#include "FightView/MatchLedgerEffectsInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace MatchLedger::Effects {
    namespace {
        using Detail::Dot;
        using Detail::EndlessLife;
        using Detail::FloatAt;
        using Detail::GameFrame;
        using Detail::LastSpawn;
        using Detail::Length;
        using Detail::LensFrame;
        using Detail::LivesUntilStopped;
        using Detail::LongestLife;
        using Detail::MostBeams;
        using Detail::MostPerEmitter;
        using Detail::Never;
        using Detail::OneOffSpawning;
        using Detail::Raises;
        using Detail::StopsAt;
        using Detail::Tau;
        using Detail::Times;
        using Detail::Turn;
        using Detail::VectorAt;
        using Detail::LifeIntegralSteps;
        using Detail::operator+;
        using Detail::operator-;
        using Detail::operator*;

        constexpr std::uint32_t CountedBits = 0xffff; // Of a particle's index: those that count a loop's or a rate's.
        // How far short of a whole number a sum of particles may fall and still have made the next.
        constexpr double Rounding = 1e-4;

        std::uint32_t Hash(std::uint32_t x) {
            x ^= x >> 16;
            x *= 0x7feb352du;
            x ^= x >> 15;
            x *= 0x846ca68bu;
            x ^= x >> 16;
            return x;
        }

        // The same numbers for the same effect, emitter and particle, every time.
        struct Random {
            std::uint32_t state;
            Random(std::uint32_t seed, std::uint32_t emitter, std::uint32_t particle) : state(Hash(seed ^ Hash(emitter * 0x9e3779b9u + Hash(particle + 0x632be5abu)))) {}
            float Next() {
                state = Hash(state + 0x6d2b79f5u);
                return static_cast<float>(state >> 8) * (1.0f / 16777216.0f);
            }

            // Where in its ranges a curve's next value lies: each axis on its own (FRawDistribution::GetValue3Random).
            Numbers For(const Curve& curve) {
                Numbers numbers = Detail::Middle;
                if (curve.op != 1)
                    for (std::size_t axis = 0; axis < curve.width; ++axis)
                        numbers[axis] = Next();
                return numbers;
            }

            Vec3 Vector(const Curve& curve, float time, Vec3 otherwise) {
                return VectorAt(curve, time, otherwise, For(curve));
            }

            float Float(const Curve& curve, float time, float otherwise) {
                return FloatAt(curve, time, otherwise, For(curve));
            }

            // One value of each curve, added up.
            Vec3 Sum(const std::vector<Curve>& curves, float time) {
                Vec3 sum;
                for (const Curve& curve : curves)
                    sum = sum + Vector(curve, time, {});
                return sum;
            }
        };

        Vec3 Cross(Vec3 a, Vec3 b) {
            return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        }

        Vec3 Normal(Vec3 a, Vec3 otherwise) {
            const float length = Length(a);
            return length > 1e-6f ? a * (1 / length) : otherwise;
        }

        // ---- Where an effect stands ----

        // An emitter's axes: x along where it faces or flies, y to its right and z up, as the game's rotations make them, each
        // as long as a unit of the effect comes to in the world. Not square to each other through a lens.
        struct Basis {
            Vec3 at, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1}, velocity;
            Vec3 ToWorld(Vec3 local) const {
                return x * local.x + y * local.y + z * local.z;
            }

            Vec3 ToLocal(Vec3 world) const {
                const Vec3 alongX = Cross(y, z), alongY = Cross(z, x), alongZ = Cross(x, y);
                const float volume = Dot(x, alongX);
                if (volume == 0) return {};
                return Vec3{Dot(world, alongX), Dot(world, alongY), Dot(world, alongZ)} * (1 / volume);
            }
        };

        Basis Along(Vec3 at, Vec3 forward, Vec3 up = {0, 0, 1}) {
            Basis basis;
            basis.at = at;
            basis.x = Normal(forward, {1, 0, 0});
            basis.y = Normal(Cross(up, basis.x), {0, 1, 0});
            basis.z = Cross(basis.x, basis.y);
            return basis;
        }

        Vec3 Of(const Position& p) {
            return {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        }

        Vec3 Of(const std::array<double, 3>& v) {
            return {static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2])};
        }

        // The part of a way from one stand to the next that something was on.
        struct Stretch {
            const Stand* from = nullptr;
            const Stand* to = nullptr;
            float lasts = 0; // Seconds.
            float share = 1; // How much of it was behind.
        };

        Stretch StretchAt(const Way& way, float ago) {
            const Stand* from = &way.stands.back();
            const Stand* to = &way.now;
            float lasts = way.since, left = ago;
            if (ago > way.since && way.stands.size() > 1) {
                const float back = (ago - way.since) / way.step;
                const std::size_t steps = (std::min)(static_cast<std::size_t>(back), way.stands.size() - 2);
                to = from - steps;
                from = to - 1;
                lasts = way.step;
                left = (back - static_cast<float>(steps)) * way.step;
            }
            return {from, to, lasts, lasts > 0 ? std::clamp(1 - left / lasts, 0.0f, 1.0f) : 1.0f};
        }

        // Turns what stands to a carrier as it is now to how that stood then.
        struct TurnedBack {
            Basis now, then;
            Vec3 operator()(Vec3 v) const {
                return then.ToWorld(now.ToLocal(v));
            }
        };

        TurnedBack TurnTo(const Stand& now, const Stand& then) {
            return {Along(now.at, now.forward, now.up), Along(then.at, then.forward, then.up)};
        }

        // Where a carried effect stood when its carrier stood at `carrier`.
        Stand StoodWith(const Placement& placement, const Stand& carrier) {
            const Stand& now = placement.carriedBy->now;
            const TurnedBack turned = TurnTo(now, carrier);
            return {carrier.at + turned(placement.at - now.at), turned(placement.forward), turned(placement.up)};
        }

        // Gives axes of a unit each the effect's size. Through a lens narrower than the view's, looking along `ahead`, they reach
        // further across the view, not deeper.
        void Enlarge(Basis& basis, const Placement& placement, Vec3 ahead) {
            basis.x = basis.x * (placement.scale * placement.stretch.x);
            basis.y = basis.y * (placement.scale * placement.stretch.y);
            basis.z = basis.z * (placement.scale * placement.stretch.z);
            if (placement.lens == 1) return;
            for (Vec3* axis : {&basis.x, &basis.y, &basis.z}) {
                const Vec3 deep = ahead * Dot(*axis, ahead);
                *axis = deep + (*axis - deep) * placement.lens;
            }
        }

        Basis BasisAt(const Placement& placement, float time) {
            if (placement.carriedBy) {
                const Way& way = *placement.carriedBy;
                const Stretch on = StretchAt(way, placement.age - (std::max)(time, -placement.flightFrom));
                const Stand from = StoodWith(placement, *on.from), to = StoodWith(placement, *on.to);
                const auto between = [&on](Vec3 a, Vec3 b) { return a + (b - a) * on.share; };
                Basis basis = Along(between(from.at, to.at), between(from.forward, to.forward), between(from.up, to.up));
                if (on.lasts > 0) basis.velocity = (to.at - from.at) * (1 / on.lasts);
                Enlarge(basis, placement, placement.lens != 1 ? TurnTo(way.now, *on.to)(placement.lensAhead) : Vec3{});
                return basis;
            }
            if (!placement.flight) {
                Basis basis = Along(placement.at, placement.forward, placement.up);
                Enlarge(basis, placement, placement.lensAhead);
                return basis;
            }
            const ShotFlight::Flight& flight = *placement.flight;
            time += placement.flightFrom;
            const float clamped = std::clamp(time, 0.0f, flight.ends);
            const auto state = ShotFlight::StateAt(flight, clamped);
            const Vec3 velocity = Of(state.velocity);
            // Lying still or gone, it keeps facing the way it last flew.
            Vec3 facing = velocity;
            if (Length(facing) < 1) {
                for (auto leg = flight.legs.rbegin(); leg != flight.legs.rend() && Length(facing) < 1; ++leg)
                    facing = Of(leg->velocity);
            }
            Basis basis = Along(Of(state.at), Length(facing) < 1 ? placement.forward : facing);
            basis.velocity = time < flight.ends ? velocity : Vec3{};
            Enlarge(basis, placement, placement.lensAhead);
            return basis;
        }

        // An effect as its particles are worked out.
        struct Scene {
            const System& system;
            const Placement& placement;
            const Eye* eye; // Null for none.
            Frame& frame;
            std::vector<Frame::Made>* made;      // By emitter.
            float madeUntil = 0;                 // Its age, or later where its particles are kept.
            Relation relation = Relation::Enemy; // Whose emitters it runs.
            float systemDelay = 0;
            const ShotFlight::Collision* world = nullptr;
            Basis now; // As it stands at its age.
            // What a unit of a sprite's, ribbon's or beam's size comes to in the world: the size of the axes, times the effect's
            // own once more through a lens, whichever way the particle faces.
            Vec3 scale;
            int level = 0;                          // Of detail, from the one up close.
            KeptParticles::Kept* leaving = nullptr; // Of an effect that moves, for the particles it leaves behind.

            bool Runs(const Emitter& emitter) const {
                return (emitter.levels >> level & 1) != 0;
            }

            Frame::Made& MadeBy(std::uint32_t emitter) const {
                return (*made)[emitter];
            }

            Basis At(float time) const {
                return time != placement.age && (placement.flight || placement.carriedBy) ? BasisAt(placement, time) : now;
            }
        };

        // An emitter running in one.
        struct Instance {
            const Scene& scene;
            std::uint32_t index;
            const Emitter& emitter;
        };

        Instance InstanceOf(const Scene& scene, std::size_t index) {
            return {scene, static_cast<std::uint32_t>(index), scene.system.emitters[index]};
        }

        // One that another asks about, as it is at the scene's level of detail.
        Instance AskedOf(const Scene& scene, int asked) {
            const auto& emitters = scene.system.emitters;
            const auto at = static_cast<std::size_t>(asked);
            if (scene.Runs(emitters[at])) return InstanceOf(scene, at);
            const auto running = std::ranges::find_if(emitters, [&](const Emitter& each) { return each.number == emitters[at].number && scene.Runs(each); });
            return InstanceOf(scene, running != emitters.end() ? static_cast<std::size_t>(running - emitters.begin()) : at);
        }

        // What a module gives along the effect's axes, or the world's, in its emitter's space.
        Vec3 InSpace(const Emitter& emitter, const Basis& axes, Vec3 v, bool inWorld) {
            if (inWorld != emitter.localSpace) return v;
            return emitter.localSpace ? axes.ToLocal(v) : axes.ToWorld(v);
        }

        Vec3 PlaceInWorld(const Emitter& emitter, const Basis& axes, Vec3 at) {
            return emitter.localSpace ? axes.at + axes.ToWorld(at) : at;
        }

        // ---- Where particles start and how they fly ----

        // Every particle an emitter has made that may still be alive, and those up to Emitter::askedFor seconds older.
        const std::vector<Birth>& BirthsOf(const Instance& instance);
        // Seconds into the loop that its emitter runs at a moment.
        float LoopTimeAt(const Instance& instance, float at);
        // A particle at a moment, for what starts on it or answers what happens to it.
        Motion SourceAt(const Instance& instance, const Birth& birth, float at);

        // Runs the modules that place a particle as it is born and set it going, each going on from where the ones before it
        // left it.
        struct Starting {
            const Instance& instance;
            const Birth& birth;
            const Basis& axes; // As the effect stood then.
            Random& random;
            Motion motion;

            Vec3 Placed(Vec3 v) const {
                return InSpace(instance.emitter, axes, v, false);
            }

            void operator()(const Emitter::Location& location) {
                motion.at = motion.at + InSpace(instance.emitter, axes, random.Vector(location.at, birth.loopTime, {}), location.inWorld);
            }

            void operator()(const Emitter::Velocity& velocity) {
                const Vec3 away = Normal(instance.emitter.localSpace ? motion.at : motion.at - axes.at, {});
                const Vec3 speed = InSpace(instance.emitter, axes, random.Vector(velocity.speed, birth.loopTime, {}), velocity.inWorld);
                motion.velocity = motion.velocity + speed + away * random.Float(velocity.radial, birth.loopTime, 0);
            }

            void operator()(const Emitter::VelocityCone& cone) {
                const float angle = random.Float(cone.angle, birth.loopTime, 0) / 360 * Tau;
                const float speed = random.Float(cone.speed, birth.loopTime, 0);
                const float around = random.Next() * Tau;
                const Vec3 across = Normal(Cross(cone.about, std::abs(cone.about.z) < 0.9f ? Vec3{0, 0, 1} : Vec3{1, 0, 0}), {});
                const Vec3 aside = across * std::cos(around) + Cross(cone.about, across) * std::sin(around);
                motion.velocity = motion.velocity + Placed((cone.about * std::cos(angle) + aside * std::sin(angle)) * speed);
            }

            void operator()(const Emitter::ParentVelocity& parent) {
                const Vec3 speed = InSpace(instance.emitter, axes, axes.velocity, true);
                motion.velocity = motion.velocity + Times(speed, random.Vector(parent.share, birth.loopTime, {1, 1, 1}));
            }

            void operator()(const Emitter::Sphere& sphere) {
                const Vec3 unit = Unit(sphere.shape);
                // Of the cube the numbers fill, what lies outside the ball is brought to its surface: near half of the particles.
                const bool onSurface = sphere.shape.surfaceOnly || Dot(unit, unit) > 1;
                Add(sphere.shape, (onSurface ? Normal(unit, {}) : unit) * random.Float(sphere.radius, birth.loopTime, 0), nullptr);
            }

            void operator()(const Emitter::Cylinder& cylinder) {
                constexpr int MostTries = 51; // The engine's, to find a point in the circle.
                Vec3 out;
                float Vec3::* const across[2] = {cylinder.axis == 0 ? &Vec3::y : &Vec3::x, cylinder.axis == 2 ? &Vec3::y : &Vec3::z};
                float Vec3::* const along = cylinder.axis == 0 ? &Vec3::x : cylinder.axis == 1 ? &Vec3::y : &Vec3::z;
                float reach = 0;
                for (int tries = 0; tries < MostTries; ++tries) {
                    out = Unit(cylinder.shape);
                    reach = std::hypot(out.*across[0], out.*across[1]);
                    if (reach <= 1) break;
                }

                float radius = random.Float(cylinder.radius, birth.loopTime, 0);
                const float height = random.Float(cylinder.height, birth.loopTime, 0) / 2;
                // One without a height is filled even where only its surface is asked for.
                if ((cylinder.shape.surfaceOnly && height != 0) || reach > 1) radius = reach > 0 ? radius / reach : 0;
                for (float Vec3::* const axis : across)
                    out.*axis *= radius;
                out.*along *= height;
                Add(cylinder.shape, out, &cylinder);
            }

            void operator()(const Emitter::OnOther& on) {
                if (on.emitter < 0) return;
                const Instance other = AskedOf(instance.scene, on.emitter);
                const std::vector<Birth>& births = BirthsOf(other);
                // The game works through an effect's emitters in their order: those before this one have made theirs of that moment.
                const bool before = other.index < instance.index;
                const auto alive = [&](const Birth& each) { return (before ? each.born <= birth.born : each.born < birth.born) && birth.born < each.DiesAt(); };
                const auto count = std::count_if(births.begin(), births.end(), alive);
                if (!count) return;
                auto left = on.inTurn ? (birth.index & CountedBits) % count : (std::min)(static_cast<std::ptrdiff_t>(random.Next() * static_cast<float>(count)), count - 1);
                const auto picked = std::find_if(births.begin(), births.end(), [&](const Birth& each) { return alive(each) && left-- == 0; });
                const Motion found = SourceAt(other, *picked, birth.born);
                motion.velocity = motion.velocity + found.velocity * on.velocityShare;
                if (other.emitter.localSpace == instance.emitter.localSpace)
                    motion.at = found.at;
                else
                    motion.at = instance.emitter.localSpace ? axes.ToLocal(found.at - axes.at) : PlaceInWorld(other.emitter, axes, found.at);
            }

        private:
            // A point of the cube around a middle, on the sides the shape reaches to.
            Vec3 Unit(const Emitter::Shape& shape) {
                Numbers unit{};
                for (std::size_t axis = 0; axis < unit.size(); ++axis) {
                    const float number = random.Next();
                    if (shape.positive[axis] && shape.negative[axis])
                        unit[axis] = number * 2 - 1;
                    else if (shape.positive[axis] || shape.negative[axis])
                        unit[axis] = shape.positive[axis] ? number : -number;
                }
                return {unit[0], unit[1], unit[2]};
            }

            // Moves on by a shape's middle and a point that far out from it, and gives the speed that has.
            void Add(const Emitter::Shape& shape, Vec3 out, const Emitter::Cylinder* cylinder) {
                const Vec3 middle = random.Vector(shape.startLocation, birth.loopTime, {});
                const Vec3 placed = Placed(middle + out);
                motion.at = motion.at + placed;
                if (!shape.velocity) return;
                const bool turnsMiddle = cylinder && cylinder->turnsMiddle;
                Vec3 away = placed - (turnsMiddle ? Placed(middle) : middle);
                if (cylinder && cylinder->acrossOnly && (instance.emitter.localSpace || !turnsMiddle)) (cylinder->axis == 0 ? away.x : cylinder->axis == 1 ? away.y : away.z) = 0;
                motion.velocity = motion.velocity + away * random.Float(shape.velocityScale, birth.loopTime, 1);
            }
        };

        // A life integral (Emitter::velocityLifeIntegral and the like) at a share of life; that share itself for none.
        Vec3 IntegralAt(const std::vector<std::array<float, 3>>& integral, float life) {
            if (integral.empty()) return {life, life, life};
            const float scaled = std::clamp(life, 0.0f, 1.0f) * LifeIntegralSteps;
            const int i = (std::min)(static_cast<int>(scaled), LifeIntegralSteps - 1);
            const float mix = scaled - static_cast<float>(i);
            const auto& a = integral[static_cast<std::size_t>(i)];
            const auto& b = integral[static_cast<std::size_t>(i) + 1];
            return {a[0] + (b[0] - a[0]) * mix, a[1] + (b[1] - a[1]) * mix, a[2] + (b[2] - a[2]) * mix};
        }

        // The seconds' worth of a rate that a multiplier over life has let through `age` seconds into a particle's life,
        // as the engine scales the rate each tick. An endless particle stays at the start of its life.
        Vec3 RateSeconds(const Curve& multiplier, const std::vector<std::array<float, 3>>& integral, bool endless, float age, float life) {
            if (!multiplier.Present()) return {age, age, age};
            if (endless) return VectorAt(multiplier, 0, {1, 1, 1}) * age;
            return IntegralAt(integral, age / life) * life;
        }

        // The seconds a particle lives.
        float LifeOf(const Instance& instance, std::uint32_t index, float loopTime) {
            if (LivesUntilStopped(instance.emitter, instance.scene.placement)) return Never;
            if (instance.emitter.endless) return EndlessLife;
            const std::uint32_t emitter = instance.emitter.follows >= 0 ? instance.scene.system.emitters[static_cast<std::size_t>(instance.emitter.follows)].number : instance.emitter.number;
            Random random(instance.scene.placement.seed ^ 0x2545f491u, emitter, index);
            float life = 0;
            for (const Curve& lifetime : instance.emitter.lifetimes)
                life += random.Float(lifetime, loopTime, 0);
            return life;
        }

        Random RandomOf(const Instance& instance, const Birth& birth) {
            return Random(instance.scene.placement.seed, instance.emitter.number, birth.index);
        }

        // Where a particle is at an age and how fast it goes with what its emitter's attractors add to its own way, `own(age)`:
        // in steps from its birth, the same at every moment it is asked, for the engine's frames.
        template<class Own>
        Motion Attracted(const Instance& instance, const Birth& birth, float age, const Own& own) {
            constexpr float Frame = 1.0f / 60, MostSteps = 64;
            const Emitter& emitter = instance.emitter;
            const float step = (std::max)(Frame, (std::min)(birth.life, EndlessLife) / MostSteps);
            Motion added;
            for (float at = 0; at < age; at += step) {
                const float lasts = (std::min)(step, age - at), loopTime = birth.loopTime + at;
                const Vec3 here = own(at).at + added.at;
                const Basis axes = instance.scene.At(birth.born + at);
                for (const Emitter::Attractor& attractor : emitter.attractors) {
                    const bool placed = !emitter.localSpace && !attractor.inWorld;
                    // The engine takes the length of the three scales for one.
                    const float size = Length(placed ? Vec3{Length(axes.x), Length(axes.y), Length(axes.z)} : Vec3{1, 1, 1});
                    const Vec3 middle = VectorAt(attractor.at, loopTime, {});
                    const Vec3 way = (placed ? axes.at + axes.ToWorld(middle) : middle) - here;
                    const float away = Length(way), reach = FloatAt(attractor.reach, loopTime, 0) * size;
                    if (away == 0 || away > reach) continue;
                    const float strength = FloatAt(attractor.strength, attractor.byNearness ? (reach - away) / reach : loopTime, 0) * (placed ? size : 1);
                    added.velocity = added.velocity + way * (strength * lasts / away);
                }
                added.at = added.at + Times(added.velocity, VectorAt(emitter.velocityLife, emitter.endless ? 0 : at / birth.life, {1, 1, 1})) * lasts;
            }
            const Motion motion = own(age);
            return {motion.at + added.at, motion.velocity + added.velocity};
        }

        // How far a speed of one and a pull of one have carried a particle, and what is left of its speed, by the multiplier over
        // its life. The engine turns that, too, as if it were a speed: its axes trade places as the effect turns.
        struct Carried {
            Vec3 bySpeed, byPull, left{1, 1, 1}, turnedOnes{1, 1, 1};
        };

        Carried CarriedAt(const Emitter& emitter, const Birth& birth, const Basis& axes, float age) {
            const float squared = age * age / 2, lived = emitter.endless ? 0 : age / birth.life;
            if (!emitter.velocityLife.Present()) return {{age, age, age}, {squared, squared, squared}};
            const auto turned = [&](Vec3 by) { return InSpace(emitter, axes, by, emitter.velocityLifeInWorld); };
            Carried carried;
            carried.left = turned(VectorAt(emitter.velocityLife, lived, {1, 1, 1}));
            carried.bySpeed = emitter.endless ? carried.left * age : turned(IntegralAt(emitter.velocityLifeIntegral, lived)) * birth.life;
            carried.byPull = emitter.endless ? carried.left * squared : turned(IntegralAt(emitter.accelerationReach, lived)) * (birth.life * birth.life);
            carried.turnedOnes = turned(carried.turnedOnes);
            return carried;
        }

        // Puts a particle that goes its own way by `motion` where its meetings with the map up to an age have brought it.
        Motion Met(const Instance& instance, const Birth& birth, const Basis& axes, float age, Motion motion) {
            const auto meetings = std::span(instance.scene.MadeBy(instance.index).meetings).subspan(birth.firstMeeting, birth.meetings);
            const auto last = std::find_if(meetings.rbegin(), meetings.rend(), [age](const Meeting& meeting) { return meeting.at <= age; });
            if (last == meetings.rend()) return motion;
            if (last->lies) return {last->off, {}};
            const Carried carried = CarriedAt(instance.emitter, birth, axes, age);
            return {motion.at + last->off + Times(last->push, carried.bySpeed - last->since), motion.velocity + Times(last->push, carried.left)};
        }

        // What a module's pull at a moment comes to. Only a local emitter's is turned: the engine adds any other's as it stands,
        // whatever the effect's turn and size.
        Vec3 Pulled(const Instance& instance, Vec3 pull, bool inWorld, float at) {
            return instance.emitter.localSpace && inWorld ? instance.scene.At(at).ToLocal(pull) : pull;
        }

        // `axes` as the effect stood at the particle's birth. The pull is the one at a moment, as the effect turns.
        Start StartOf(const Instance& instance, const Birth& birth, const Basis& axes, float at, Random random) {
            const Emitter& emitter = instance.emitter;
            Starting starting{instance, birth, axes, random, birth.from ? *birth.from : Motion{emitter.localSpace ? Vec3{} : axes.at, {}}};
            for (const auto& start : emitter.starts)
                std::visit(starting, start);

            Vec3 pull;
            if (!emitter.directLocation.Present())
                for (const Emitter::Acceleration& acceleration : emitter.accelerations)
                    pull = pull + Pulled(instance, random.Vector(acceleration.by, birth.loopTime, {}), acceleration.inWorld, at);
            return {starting.motion, pull, random.state};
        }

        // Where a particle is at a moment and how fast it goes, by its random numbers' first: what the engine's modules add up to
        // over its frames. Without what orbits add, which only its drawing knows of.
        Motion MotionAt(const Instance& instance, const Birth& birth, float at, Random& random) {
            const Emitter& emitter = instance.emitter;
            if (birth.leader >= 0) {
                const Instance led = AskedOf(instance.scene, emitter.follows);
                return SourceAt(led, BirthsOf(led)[static_cast<std::size_t>(birth.leader)], at);
            }
            if (const Vec3 socket = instance.scene.placement.target; emitter.onSocket && socket != Vec3{}) {
                const Basis now = instance.scene.At(at);
                return {emitter.localSpace ? now.ToLocal(socket - now.at) : socket, {}};
            }
            // As the effect stood when it was born, where something goes by that.
            const Basis axes = !birth.start || emitter.velocityLife.Present() ? instance.scene.At(birth.born) : Basis{};
            const Start begun = birth.start ? *birth.start : StartOf(instance, birth, axes, at, random);
            const Motion& start = begun.motion;
            random.state = begun.random;
            const float age = at - birth.born;
            if (emitter.directLocation.Present()) {
                // The engine holds an endless particle at the start of its life.
                const float lived = emitter.endless ? 0 : age / birth.life;
                constexpr float Step = 0.02f;
                const Numbers numbers = random.For(emitter.directLocation);
                const Vec3 here = VectorAt(emitter.directLocation, lived, {}, numbers);
                const Vec3 way = emitter.endless ? Vec3{} : (VectorAt(emitter.directLocation, lived + Step, {}, numbers) - here) * (1 / (Step * birth.life));
                const Vec3 added = random.Vector(emitter.directOffset, birth.loopTime, {});
                if (emitter.localSpace) return {here + added, way};
                const Basis carried = instance.scene.At(at);
                return {carried.at + carried.ToWorld(here) + added, carried.ToWorld(way)};
            }

            const auto own = [&](float age) {
                const Carried carried = CarriedAt(emitter, birth, axes, age);
                Motion motion{start.at + Times(start.velocity, carried.bySpeed) + Times(begun.pull, carried.byPull), start.velocity + begun.pull * age};
                if (emitter.accelerationLife.Present()) {
                    const float lived = emitter.endless ? 0 : age / birth.life;
                    const Vec3 first = VectorAt(emitter.accelerationLife, 0, {});
                    const Vec3 gained = emitter.endless ? first * age : IntegralAt(emitter.accelerationLifeSpeed, lived) * birth.life;
                    const Vec3 reached = emitter.endless ? Times(first, carried.byPull) : Times(IntegralAt(emitter.accelerationLifeReach, lived), carried.turnedOnes) * (birth.life * birth.life);
                    motion.velocity = motion.velocity + Pulled(instance, gained, emitter.accelerationLifeInWorld, at);
                    motion.at = motion.at + Pulled(instance, reached, emitter.accelerationLifeInWorld, at);
                }
                motion.velocity = Times(motion.velocity, carried.left);
                return motion;
            };
            const Motion motion = emitter.attractors.empty() ? own(age) : Attracted(instance, birth, age, own);
            return birth.meetings ? Met(instance, birth, axes, age, motion) : motion;
        }

        // ---- Particles as they are drawn ----

        struct Particle {
            float lived = 0; // The share of its life behind it.
            Vec3 at;         // In the world.
            Vec3 velocity;   // In its emitter's space.
            Vec3 step;       // How far it went in the world in the game's last frame.
            Vec3 size;       // In the effect's units.
            std::array<float, 4> color{1, 1, 1, 1}, dynamic{1, 1, 1, 1};
            float rotation = 0;
            std::uint16_t frame = 0, nextFrame = 0;
            float frameBlend = 0;
            Vec3 meshTurns;
            float towardEye = 0; // Engine units it is drawn nearer the eye than it is, further when negative.
        };

        // A particle's size and colour, by `steps`, those of its emitter's modules in their order. Without a size of its own it
        // has none.
        void Shade(const Emitter& emitter, std::span<const Step> steps, float loopTime, float age, float told, Random& random, Particle& particle) {
            const float lived = particle.lived;
            Vec3 base = random.Sum(emitter.startSizes, loopTime);
            // A ribbon keeps the size its points have once their modules spawned them, SizeMultiplyLife's first value in it, and
            // multiplies that over their life (FParticleRibbonEmitterInstance::Spawn_Source).
            if (emitter.kind == Kind::Ribbon)
                for (const Step& step : emitter.steps)
                    if (step.what == Step::What::SizeMultiplyLife && step.axes[0]) base.x *= random.Vector(step.value, 0, {1, 1, 1}).x;
            Vec3 size = base;
            Vec3 color = random.Vector(emitter.startColor, loopTime, {1, 1, 1});
            float alpha = random.Float(emitter.startAlpha, loopTime, 1);
            for (const Step& step : steps) {
                switch (step.what) {
                    case Step::What::SizeScaleByTime:
                    case Step::What::SizeMultiplyLife: {
                        const Vec3 by = random.Vector(step.value, step.what == Step::What::SizeScaleByTime ? age : lived, {1, 1, 1});
                        if (step.axes[0]) size.x *= by.x;
                        if (step.axes[1]) size.y *= by.y;
                        if (step.axes[2]) size.z *= by.z;
                        break;
                    }
                    case Step::What::SizeScale: {
                        const Vec3 by = random.Vector(step.value, lived, {1, 1, 1});
                        size = {step.axes[0] ? base.x * by.x : size.x, step.axes[1] ? base.y * by.y : size.y, step.axes[2] ? base.z * by.z : size.z};
                        break;
                    }
                    case Step::What::SizeMultiplyVelocity: {
                        const Vec3 by = random.Vector(step.value, lived, {1, 1, 1}) * Length(particle.velocity);
                        float* const axes[3] = {&size.x, &size.y, &size.z};
                        const float times[3] = {by.x, by.y, by.z};
                        for (std::size_t axis = 0; axis < 3; ++axis) {
                            if (!step.axes[axis]) continue;
                            float& value = *axes[axis];
                            value *= times[axis];
                            if (step.lowest[axis] > 0) value = (std::max)(value, step.lowest[axis]);
                            if (step.highest[axis] > 0) value = (std::min)(value, step.highest[axis]);
                        }
                        break;
                    }
                    case Step::What::ColorOverLife:
                        color = random.Vector(step.value, lived, color);
                        alpha = random.Float(step.alpha, lived, alpha);
                        if (step.alphaFed && told != 1) alpha = step.alphaFed->Of(told);
                        break;
                    case Step::What::ColorScaleOverLife: {
                        color = Times(color, random.Vector(step.value, lived, {1, 1, 1}));
                        const float by = random.Float(step.alpha, lived, 1);
                        alpha *= step.alphaFed && told != 1 ? step.alphaFed->Of(told) : by;
                        break;
                    }
                }
            }
            particle.size = size;
            particle.color = {color.x, color.y, color.z, alpha};
        }

        // Which of its image's frames a particle shows.
        void PickFrame(const Emitter& emitter, float age, Random& random, Particle& particle) {
            const int frames = emitter.framesX * emitter.framesY;
            if (frames <= 1) return;
            if (emitter.onlyFrame >= 0) {
                particle.frame = particle.nextFrame = static_cast<std::uint16_t>(emitter.onlyFrame);
                return;
            }
            const float pick = random.Next();
            const bool film = emitter.movieRate.Present() && !emitter.randomFrame;
            float chosen = 0;
            if (film) {
                const float first = emitter.movieStart < 0 ? std::floor(pick * static_cast<float>(frames)) : static_cast<float>(emitter.movieStart);
                chosen = std::fmod(first + age * (std::max)(random.Float(emitter.movieRate, particle.lived, 0), 0.0f), static_cast<float>(frames));
            } else {
                chosen = std::clamp(emitter.randomFrame ? pick * static_cast<float>(frames) : FloatAt(emitter.subImage, particle.lived, 0, {pick}), 0.0f, static_cast<float>(frames - 1));
            }
            particle.frame = static_cast<std::uint16_t>(chosen);
            // A film runs on from its last image into its first.
            particle.nextFrame = static_cast<std::uint16_t>(film ? (static_cast<int>(chosen) + 1) % frames : (std::min)(static_cast<int>(chosen) + 1, frames - 1));
            particle.frameBlend = emitter.blendFrames ? chosen - std::floor(chosen) : 0;
            if (!emitter.blendFrames) particle.nextFrame = particle.frame;
        }

        // What the emitter hands its material for a particle.
        void SetDynamic(const Instance& instance, const Birth& birth, float at, Random& random, Particle& particle) {
            using From = DynamicParameter::From;
            for (std::size_t i = 0; i < instance.emitter.dynamicParameters.size(); ++i) {
                const DynamicParameter& parameter = instance.emitter.dynamicParameters[i];
                // Emitter time is the time into its loop; spawn-only values are those at birth.
                const float when = parameter.emitterTime ? (parameter.spawnOnly ? birth.loopTime : LoopTimeAt(instance, at)) : (parameter.spawnOnly ? 0 : particle.lived);
                const float value = random.Float(parameter.value, when, 1);
                const Vec3 way = particle.velocity;
                const float velocity = parameter.from == From::VelocityX ? way.x : parameter.from == From::VelocityY ? way.y : parameter.from == From::VelocityZ ? way.z : Length(way);
                particle.dynamic[i] = parameter.from == From::Value ? value : parameter.scaleVelocity ? velocity * value : velocity;
            }
        }

        // Where in the world a particle was born, as it stands now for a local emitter.
        Vec3 StartedAt(const Instance& instance, const Birth& birth, float now) {
            Random random = RandomOf(instance, birth);
            return PlaceInWorld(instance.emitter, instance.scene.At(now), MotionAt(instance, birth, birth.born, random).at);
        }

        // How far a particle's orbits draw it off its place, in the effect's axes (FParticleEmitterInstance::CalculateOrbitOffset).
        Vec3 OrbitAt(const Instance& instance, const Birth& birth, float at) {
            const Emitter& emitter = instance.emitter;
            Random random(instance.scene.placement.seed ^ 0x1f83d9abu, emitter.number, birth.index);
            const auto valueAt = [&](const Emitter::Orbit::Part& part, const Numbers& numbers, float time) {
                Vec3 value;
                if (part.atBirth) value = VectorAt(part.value, part.emitterTime ? birth.loopTime : 0, {}, numbers);
                if (part.overLife) value = value + VectorAt(part.value, part.emitterTime ? LoopTimeAt(instance, time) : emitter.endless ? 0 : (time - birth.born) / birth.life, {}, numbers);
                return value;
            };

            Vec3 off;
            Basis turned;
            for (const Emitter::Orbit& orbit : emitter.orbits) {
                const Vec3 offset = valueAt(orbit.offset, random.For(orbit.offset.value), at);
                Vec3 turns = valueAt(orbit.rotation, random.For(orbit.rotation.value), at);
                const int pieces = orbit.rate.overLife ? 8 : 1;
                const float piece = (at - birth.born) / static_cast<float>(pieces);
                const Numbers numbers = random.For(orbit.rate.value);
                Vec3 rate;
                for (int i = 0; i < pieces; ++i) {
                    if (i == 0 || !orbit.rate.value.Constant()) rate = valueAt(orbit.rate, numbers, birth.born + (static_cast<float>(i) + 0.5f) * piece);
                    turns = turns + rate * piece;
                }
                // One that doesn't turn isn't turned by those before it either.
                if (Length(turns) < 1e-4f) {
                    off = off + offset;
                    continue;
                }
                const Turn turn(turned.ToWorld(turns));
                for (Vec3* axis : {&turned.x, &turned.y, &turned.z})
                    *axis = turn(*axis);
                off = off + turned.ToWorld(offset);
            }
            return off;
        }

        // Whether one of its emitter's boxes has ended a particle on its straight way from `from`.
        bool OutOfBounds(const Instance& instance, const Basis& axes, Vec3 from, Vec3 to) {
            using In = Emitter::Bound::In;
            constexpr float Vec3::* Axes[] = {&Vec3::x, &Vec3::y, &Vec3::z};
            return std::any_of(instance.emitter.bounds.begin(), instance.emitter.bounds.end(), [&](const Emitter::Bound& bound) {
                const auto placed = [&](Vec3 at) { return bound.in == In::World ? at : bound.in == In::Effect ? axes.ToLocal(at - axes.at) : at - axes.at; };
                const Vec3 ends = placed(to), starts = bound.endsInside ? placed(from) : ends;
                // The share of its way within the box.
                float enters = 0, leaves = 1;
                for (const auto axis : Axes) {
                    const float start = starts.*axis, way = ends.*axis - start;
                    float low = bound.low.*axis - start, high = bound.high.*axis - start;
                    if (way == 0) {
                        if (low >= 0 || high <= 0) return !bound.endsInside;
                        continue;
                    }
                    low /= way, high /= way;
                    enters = (std::max)(enters, (std::min)(low, high));
                    leaves = (std::min)(leaves, (std::max)(low, high));
                }
                return bound.endsInside == (enters < leaves);
            });
        }

        // A particle at a moment of the effect, nothing when it isn't alive then or `eye`, unless null, is surely too far to see it.
        std::optional<Particle> Evaluate(const Instance& instance, const Birth& birth, float at, const Eye* eye) {
            const Emitter& emitter = instance.emitter;
            const Scene& scene = instance.scene;
            const Placement& placement = scene.placement;
            const float age = at - birth.born, life = birth.life, loopTime = birth.loopTime;
            if (age < 0 || life <= 0 || at >= birth.DiesAt() || (LivesUntilStopped(emitter, placement) && at >= placement.activeFor)) return std::nullopt;
            Random random = RandomOf(instance, birth);
            Particle particle;
            particle.lived = emitter.endless ? 0 : age / life;
            const Motion motion = MotionAt(instance, birth, at, random);
            particle.velocity = motion.velocity;

            const Basis axes = emitter.localSpace ? scene.At(at) : Basis{};
            particle.at = PlaceInWorld(emitter, axes, motion.at);
            const float frame = placement.foreground ? LensFrame : GameFrame;
            particle.step = (emitter.localSpace ? axes.ToWorld(motion.velocity) : motion.velocity) * frame;
            if (!emitter.bounds.empty()) {
                const bool byWay = std::any_of(emitter.bounds.begin(), emitter.bounds.end(), [](const Emitter::Bound& bound) { return bound.endsInside; });
                if (OutOfBounds(instance, scene.At(at), byWay ? StartedAt(instance, birth, at) : particle.at, particle.at)) return std::nullopt;
            }
            if (!emitter.orbits.empty()) {
                const Basis turned = scene.At(at);
                const Vec3 orbited = turned.ToWorld(OrbitAt(instance, birth, at));
                particle.at = particle.at + orbited;
                if (emitter.facing == Facing::Velocity) {
                    // The engine doesn't turn the last frame's offset of one in the world to the effect, which bends its streak.
                    const Vec3 before = OrbitAt(instance, birth, at - frame);
                    particle.step = particle.step + orbited - (emitter.localSpace ? turned.ToWorld(before) : before);
                }
            }
            if (eye && emitter.farCulled && !emitter.cameraOffset.Present() && !placement.foreground && Length(eye->at - particle.at) >= emitter.farCull) return std::nullopt;

            Shade(emitter, emitter.steps, loopTime, age, placement.told, random, particle);
            for (float& channel : particle.color)
                channel *= placement.fade;
            const float turned = RateSeconds(emitter.rotationRateLife, emitter.rotationLifeIntegral, emitter.endless, age, life).x;
            particle.rotation = (random.Sum(emitter.startRotations, loopTime).x + random.Sum(emitter.rotationRates, loopTime).x * turned) * Tau;
            PickFrame(emitter, age, random, particle);
            if (emitter.kind == Kind::Mesh) {
                const float aboutEach = particle.rotation / Tau;
                particle.meshTurns = emitter.meshTurn.by == Emitter::MeshTurn::By::Rotation ? Vec3{aboutEach, aboutEach, aboutEach} : random.Sum(emitter.meshRotations, loopTime) + Times(random.Sum(emitter.meshRotationRates, loopTime), RateSeconds(emitter.meshRotationRateLife, emitter.meshRotationLifeIntegral, emitter.endless, age, life));
                if (emitter.meshRotationRateAdded.Present()) particle.meshTurns = particle.meshTurns + RateSeconds(emitter.meshRotationRateAdded, emitter.meshRotationAddedIntegral, emitter.endless, age, life);
            }
            if (emitter.dynamic) SetDynamic(instance, birth, at, random, particle);
            particle.towardEye = random.Float(emitter.cameraOffset, emitter.cameraOffsetStays ? 0 : particle.lived, 0);
            if (emitter.cameraOffsetStays && !emitter.localSpace) particle.towardEye *= placement.scale * (std::max)({placement.stretch.x, placement.stretch.y, placement.stretch.z});
            return particle;
        }

        // ---- Meeting the map ----

        Position PositionOf(Vec3 v) {
            return {v.x, v.y, v.z};
        }

        // The map an emitter's particles meet, while its effect is near enough an eye for the game to check them; else null.
        const ShotFlight::Collision* CollidesWith(const Instance& instance) {
            const auto& collision = instance.emitter.collision;
            const Scene& scene = instance.scene;
            return collision.on && scene.eye && (collision.within <= 0 || Length(scene.eye->at - scene.now.at) <= collision.within) ? scene.world : nullptr;
        }

        // What the map makes of a particle that meets it as `met`, whose size is the share of it that reaches ahead: thrown back
        // with what it keeps of its speed, or, the last time, put that share off the point, whichever way that faces.
        Meeting MeetingOf(const Instance& instance, const Birth& birth, float age, const Particle& met, Vec3 point, Vec3 normal, Vec3 keeps, bool last) {
            const Emitter& emitter = instance.emitter;
            const Carried carried = CarriedAt(emitter, birth, instance.scene.At(birth.born), age);
            const Basis axes = instance.scene.At(birth.born + age);
            Meeting meeting{age, point};
            meeting.since = carried.bySpeed;
            if (birth.meetings) {
                const Meeting& before = instance.scene.MadeBy(instance.index).meetings.back();
                meeting.off = before.off + Times(before.push, carried.bySpeed - before.since);
                meeting.push = before.push;
            }

            if (last) {
                const auto placed = [&](Vec3 at) { return emitter.localSpace ? axes.ToLocal(at - axes.at) : at; };
                meeting.lies = emitter.collision.last == Emitter::Collision::Last::Holds;
                meeting.off = placed(point + met.size) + (meeting.lies ? Vec3{} : meeting.off - placed(met.at));
                return meeting;
            }

            const auto whole = [](float speed, float left) { return left != 0 ? speed / left : 0; };
            const Vec3 speed{whole(met.velocity.x, carried.left.x), whole(met.velocity.y, carried.left.y), whole(met.velocity.z, carried.left.z)};
            const Vec3 came = emitter.localSpace ? axes.ToWorld(speed) : speed;
            meeting.push = meeting.push + InSpace(emitter, axes, Times(came - normal * (2 * Dot(came, normal)), keeps), true) - speed;
            return meeting;
        }

        // Follows a particle up to a moment of its effect and keeps its meetings with the map, as the engine finds them each
        // frame (UParticleModuleCollision::Update): by a ray from it that reaches ahead by a share of its size. In pieces of its
        // life, so the same at every moment it is asked.
        void MeetMap(const Instance& instance, const ShotFlight::Collision& world, Birth& birth, float followedUntil) {
            constexpr int BentPieces = 8, MostPieces = 16, Halvings = 8;
            constexpr float Level = 0.9f;
            const Emitter& emitter = instance.emitter;
            const Emitter::Collision& collision = emitter.collision;
            const Scene& scene = instance.scene;
            const float life = (std::min)(birth.life, EndlessLife);
            const float until = (std::min)(followedUntil - birth.born, life);
            if (until <= collision.delay) return;
            const bool pullTurns = emitter.localSpace && std::any_of(emitter.accelerations.begin(), emitter.accelerations.end(), [](const Emitter::Acceleration& each) { return each.inWorld; });
            if (!pullTurns) birth.start = StartOf(instance, birth, scene.At(birth.born), birth.born, RandomOf(instance, birth));

            const auto particleAt = [&](float age) {
                Random own = RandomOf(instance, birth);
                Particle particle;
                particle.lived = emitter.endless ? 0 : age / birth.life;
                const Motion motion = MotionAt(instance, birth, birth.born + age, own);
                particle.at = emitter.localSpace ? PlaceInWorld(emitter, scene.At(birth.born + age), motion.at) : motion.at;
                particle.velocity = motion.velocity;
                Shade(emitter, std::span(emitter.steps).first(collision.sizedBy), birth.loopTime, age, scene.placement.told, own, particle);
                particle.size = Times(particle.size, scene.scale) * collision.ahead;
                return particle;
            };

            Random random(scene.placement.seed ^ 0x510e527fu, emitter.number, birth.index);
            auto left = std::lround(random.Float(collision.times, birth.loopTime, 0));
            const Vec3 keeps = random.Vector(collision.keeps, birth.loopTime, {});
            const bool straight = emitter.accelerations.empty() && !emitter.accelerationLife.Present() && emitter.attractors.empty();
            const float piece = (life - collision.delay) / static_cast<float>(straight ? 1 : BentPieces);
            std::vector<Meeting>& meetings = scene.MadeBy(instance.index).meetings;
            birth.firstMeeting = static_cast<std::uint32_t>(meetings.size());
            float from = collision.delay;
            Vec3 start = particleAt(from).at;
            for (int i = 0; i < MostPieces && from < until; ++i) {
                float to = (std::min)(from + piece, life);
                const Particle there = particleAt(to);
                const float length = Length(there.at - start);
                const Vec3 along = Normal(there.at - start, {});
                const Vec3 square = Times(along, along);
                const float reach = length + Dot(square, there.size);
                const auto hit = length > 0.01f ? world.Trace(PositionOf(start), PositionOf(start + along * reach)) : std::nullopt;
                if (!hit) {
                    from = to;
                    start = there.at;
                    continue;
                }

                // It turns back from where it last stood short of the map.
                const float room = hit->fraction * reach;
                for (int halving = 0; halving < Halvings; ++halving) {
                    const float middle = (from + to) / 2;
                    const Particle then = particleAt(middle);
                    (Length(then.at - start) + Dot(square, then.size) < room ? from : to) = middle;
                }
                if (from > until) return;
                const Particle met = particleAt(from);
                const Vec3 normal{hit->normal[0], hit->normal[1], hit->normal[2]};
                if (!collision.floorsCount || std::abs(normal.z) >= Level) --left;
                const bool last = left < 1;
                meetings.push_back(MeetingOf(instance, birth, from, met, start + along * room, normal, keeps, last));
                ++birth.meetings;
                if (last) {
                    if (collision.last == Emitter::Collision::Last::Ends) birth.ends = from;
                    return;
                }
                start = met.at;
            }
        }

        // MeetMap for a particle of an effect that moves. Once it is left in the world it flies by how it set off alone, so
        // that it is followed once, for all of its life.
        void MeetMapOnce(const Instance& instance, const ShotFlight::Collision& world, Birth& birth) {
            const Emitter& emitter = instance.emitter;
            KeptParticles::Kept* const kept = instance.scene.leaving;
            if (!kept || emitter.localSpace || emitter.onSocket || emitter.directLocation.Present() || !emitter.attractors.empty()) return MeetMap(instance, world, birth, instance.scene.madeUntil);

            const Start start = StartOf(instance, birth, instance.scene.At(birth.born), birth.born, RandomOf(instance, birth));
            // Rounding has it set off a little apart in each picture, and so does the last step of the way that its effect went.
            const auto alike = [](Vec3 a, Vec3 b) { return Length(a - b) < 0.05f; };
            const auto known = std::ranges::find_if(kept->leftBefore, [&](const KeptParticles::Left& each) { return each.emitter == instance.index && each.birth.index == birth.index && each.birth.born == birth.born && alike(each.birth.start->motion.at, start.motion.at) && alike(each.birth.start->motion.velocity, start.motion.velocity); });
            std::vector<Meeting>& meetings = instance.scene.MadeBy(instance.index).meetings;
            const auto first = static_cast<std::uint32_t>(meetings.size());
            if (known != kept->leftBefore.end()) {
                birth = known->birth;
                birth.firstMeeting = first;
                meetings.insert(meetings.end(), known->meetings.begin(), known->meetings.end());
                kept->left.push_back(std::move(*known));
                return;
            }

            birth.start = start;
            MeetMap(instance, world, birth, Never);
            kept->left.push_back({instance.index, birth, {meetings.begin() + first, meetings.end()}});
        }

        // When something that events tell of happened to a particle, and where it was then and how fast it went, as the engine
        // hands that on: in its emitter's space, but for where it met the map, which is always the world's.
        struct Happened {
            float at = 0; // Seconds into the effect.
            Motion motion;
        };

        std::optional<Happened> HappenedTo(const Instance& instance, const Birth& birth, Emitter::Moment moment, float now) {
            constexpr float JustBefore = 0.001f;
            const auto before = [&](float at) { return SourceAt(instance, birth, (std::max)(birth.born, at - JustBefore)); };
            if (moment == Emitter::Moment::Birth) return Happened{birth.born, SourceAt(instance, birth, birth.born)};
            if (moment == Emitter::Moment::Contact) {
                if (!birth.meetings) return std::nullopt;
                const Meeting& first = instance.scene.MadeBy(instance.index).meetings[birth.firstMeeting];
                const float at = birth.born + first.at;
                return Happened{at, {first.point, before(at).velocity}};
            }
            const float dies = birth.DiesAt();
            if ((instance.emitter.endless && !birth.ends) || dies > now) return std::nullopt;
            return Happened{dies, before(dies)};
        }

        // ---- When particles are born ----

        // How fast a projectile or what carries an effect goes at a moment of the effect.
        float SpeedAt(const Placement& placement, float time) {
            if (placement.carriedBy) {
                const Stretch on = StretchAt(*placement.carriedBy, placement.age - time);
                return on.lasts > 0 ? Length(on.to->at - on.from->at) / on.lasts : 0;
            }
            const float at = time + placement.flightFrom;
            if (!placement.flight || at < 0 || at >= placement.flight->ends) return 0;
            return Length(Of(ShotFlight::StateAt(*placement.flight, at).velocity));
        }

        // Calls each(from, until, speed, counted) for the stretches an effect went at one speed, in seconds into the effect: a
        // grenade goes slower with every bounce and then lies still. Those of a way whose length is counted anew now and then
        // start with the last count before `oldest`, and `counted` is the number of theirs.
        template<class Each>
        void EachPace(const Placement& placement, float oldest, Each&& each) {
            if (placement.carriedBy) {
                const Way& way = *placement.carriedBy;
                const float began = -placement.flightFrom, step = way.step;
                const float firstAt = placement.age - way.since - static_cast<float>(way.stands.size() - 1) * step;
                const auto countOf = [&way](double stand) { return std::floor((static_cast<double>(way.first) + stand) / way.countedEvery); };
                const double from = countOf(std::floor((oldest - firstAt) / step)) * way.countedEvery - static_cast<double>(way.first);
                for (auto i = static_cast<std::size_t>((std::max)(from, 0.0)); i < way.stands.size(); ++i) {
                    const bool last = i + 1 == way.stands.size();
                    const float at = firstAt + static_cast<float>(i) * step;
                    const float until = last ? placement.age : at + step;
                    if (until <= (std::max)(at, began)) continue;
                    const Vec3 moved = (last ? way.now : way.stands[i + 1]).at - way.stands[i].at;
                    each((std::max)(at, began), until, Length(moved) / (until - at), static_cast<std::uint32_t>(static_cast<long long>(countOf(static_cast<double>(i)))));
                }
                return;
            }
            if (!placement.flight) return;
            constexpr float Longest = 0.1f; // On a curve, whose speed changes all along.
            const ShotFlight::Flight& flight = *placement.flight;
            const float began = placement.flightFrom;
            for (std::size_t i = 0; i < flight.legs.size(); ++i) {
                const ShotFlight::Leg& leg = flight.legs[i];
                const float ends = i + 1 < flight.legs.size() ? flight.legs[i + 1].start : flight.ends;
                float at = (std::max)(i ? leg.start : 0, began);
                const bool curves = leg.gravity != 0 || leg.drag != 0;
                const int pieces = curves ? static_cast<int>(std::ceil((ends - at) / Longest)) : 1;
                const float piece = (ends - at) / static_cast<float>((std::max)(pieces, 1));
                for (int part = 0; part < pieces && piece > 0; ++part, at += piece)
                    each(at - began, at + piece - began, Length(Of(ShotFlight::StateAt(flight, at + piece / 2).velocity)), 0u);
            }
        }

        // An emitter's loops as one effect runs them. The game draws a loop's wait and length between least and most, once
        // for the effect or anew for each loop; drawn ones come round again here.
        struct Loops {
            static constexpr int MostDrawn = 32;
            struct Loop {
                float begins = 0; // Seconds into the effect, its wait over.
                float lasts = 0;
            };

            std::array<Loop, MostDrawn> round{};
            int drawn = 1;
            int count = 1 << 20;
            float lead = 0; // What only the first loop waits.
            float roundLasts = 0;

            explicit Loops(const Instance& instance) {
                constexpr float Shortest = 0.01f;
                const Emitter& emitter = instance.emitter;
                Random random(instance.scene.placement.seed, emitter.number, 0x1b873593u);
                const auto between = [&random](float low, float high) { return low < high ? low + (high - low) * random.Next() : high; };
                if (emitter.loops > 0) count = emitter.loops;
                if (emitter.drawsEachLoop) drawn = (std::min)(MostDrawn, count);
                for (int i = 0; i < drawn; ++i) {
                    const float wait = between(emitter.delayLow, emitter.delay) + instance.scene.systemDelay;
                    if (!emitter.delayFirstLoopOnly) {
                        roundLasts += wait;
                    } else if (i == 0) {
                        lead = wait;
                    }
                    Loop& loop = round[static_cast<std::size_t>(i)];
                    loop = {roundLasts, (std::max)(between(emitter.durationLow, emitter.duration), Shortest)};
                    roundLasts += loop.lasts;
                }
            }

            Loop At(int loop) const {
                Loop at = round[static_cast<std::size_t>(loop % drawn)];
                at.begins += lead + static_cast<float>(loop / drawn) * roundLasts;
                return at;
            }

            // The first loop of the round that runs at `time`.
            int RoundAt(float time) const {
                return time > lead ? static_cast<int>((time - lead) / roundLasts) * drawn : 0;
            }

            // Seconds into the loop that runs at `time`, below zero in its wait. The emitter's clock goes round after its last one, too.
            float TimeAt(float time) const {
                int loop = RoundAt(time);
                while (At(loop).begins + At(loop).lasts <= time)
                    ++loop;
                return time - At(loop).begins;
            }
        };

        float LoopTimeAt(const Instance& instance, float at) {
            return Loops(instance).TimeAt(at);
        }

        // The particles an emitter whose rate changes has made by `time` into its loop.
        float MadeBy(const Emitter& emitter, float time) {
            const std::size_t steps = emitter.made.size() - 1;
            const float at = std::clamp(time / emitter.madeUntil, 0.0f, 1.0f) * static_cast<float>(steps);
            const std::size_t step = (std::min)(static_cast<std::size_t>(at), steps - 1);
            const float within = emitter.made[step] + (emitter.made[step + 1] - emitter.made[step]) * (at - static_cast<float>(step));
            return within + (std::max)(0.0f, time - emitter.madeUntil) * emitter.madeAfter;
        }

        // The moment into its loop that such an emitter has made `amount` by. `step` carries on from the amount before, as
        // they are asked for in order.
        float BornAt(const Emitter& emitter, float amount, std::size_t& step) {
            const std::size_t steps = emitter.made.size() - 1;
            const float each = emitter.madeUntil / static_cast<float>(steps);
            for (; step < steps; ++step) {
                const float before = emitter.made[step];
                const float after = emitter.made[step + 1];
                if (after > amount) return each * (static_cast<float>(step) + std::clamp((amount - before) / (after - before), 0.0f, 1.0f));
            }
            return emitter.madeUntil + (std::max)(0.0f, amount - emitter.made.back()) / (std::max)(emitter.madeAfter, 1e-6f);
        }

        // What an emitter's rate or its way has summed to, in particles, and the next whole number of it that makes one.
        struct Sum {
            double made = 0;
            long long next = 1;

            // Goes on to `until` in all, calling make(number) for each whole number it reaches, but for those reached by
            // `passed`, too long ago. One due just as it ends waits for more.
            template<class Make>
            void Add(double passed, double until, Make&& make) {
                next = (std::max)({next, static_cast<long long>(std::ceil(passed - Rounding)), static_cast<long long>(std::ceil(until)) - MostPerEmitter});
                for (; static_cast<double>(next) < until - Rounding; ++next)
                    make(next);
                made = until;
            }
        };

        // Adds the particles an emitter makes by itself, oldest first. As the engine's, one is born each time what the rate has
        // summed to since the effect began, from loop to loop, reaches a whole number, and one each time the way gone does so on
        // a sum of its own (FParticleEmitterInstance::Spawn, UParticleModuleSpawnPerUnit::GetSpawnAmount).
        void AddOwnBirths(const Instance& instance, Frame::Made& made) {
            const Emitter& emitter = instance.emitter;
            const Placement& placement = instance.scene.placement;
            const float now = placement.age;
            const float stop = (std::min)(StopsAt(emitter, placement), instance.scene.madeUntil);
            if (stop < 0) return;
            const bool untilStopped = LivesUntilStopped(emitter, placement);
            const float oldest = untilStopped ? -Never : now - LongestLife(emitter) - emitter.askedFor;

            struct Born {
                std::uint32_t index;
                float at;
                float loopTime;
            };

            Born newest[MostPerEmitter];
            int count = 0;
            const auto keep = [&](std::uint32_t index, float at, float loopBegins) {
                if (at < oldest || at > stop) return;
                // A ring: past the limit, the newest replace the oldest.
                newest[count++ % MostPerEmitter] = {index, at, at - loopBegins};
            };

            const Loops loops(instance);
            int first = loops.RoundAt(oldest);
            // Particles that live until the effect stops, in an endless loop, would have every loop walked from the start, as
            // a map's effects running since the match began. Only the newest fill the ring, so the walk starts near the end.
            constexpr int LoopsBack = 640;
            if (untilStopped && emitter.loops <= 0) first = (std::max)(0, loops.RoundAt(stop) - LoopsBack / loops.drawn * loops.drawn);

            const double rate = static_cast<double>(FloatAt(emitter.rate, 0, 0)) * FloatAt(emitter.rateScale, 0, 1);
            const bool ownRate = emitter.ownRate && (rate > 0 || !emitter.made.empty());
            const auto madeBy = [&](float time) { return emitter.made.empty() ? time * rate : MadeBy(emitter, time); };
            Sum own;
            for (int i = 0; i < loops.drawn && ownRate && first > 0; ++i)
                own.made += static_cast<double>(first / loops.drawn) * madeBy(loops.round[static_cast<std::size_t>(i)].lasts);

            for (int loop = first; loop < loops.count; ++loop) {
                const Loops::Loop running = loops.At(loop);
                if (running.begins > stop) break;
                for (std::size_t b = 0; b < emitter.bursts.size(); ++b) {
                    const Burst& burst = emitter.bursts[b];
                    if (burst.time >= running.lasts) continue;
                    Random random(placement.seed ^ 0x5bd1e995u, emitter.number, static_cast<std::uint32_t>(loop * 64 + b));
                    const int number = burst.countLow >= 0 ? burst.countLow + static_cast<int>(std::lround(random.Next() * static_cast<float>(burst.count - burst.countLow))) : burst.count;
                    for (int i = 0; i < number && i < MostPerEmitter; ++i)
                        keep(0x80000000u | (static_cast<std::uint32_t>(loop) & 0x7fffu) << 16 | (static_cast<std::uint32_t>(b * 512 + i) & 0xffffu), running.begins + burst.time, running.begins);
                }
                if (!ownRate) continue;
                const double before = own.made;
                const float ends = (std::min)(running.lasts, stop - running.begins);
                std::size_t step = 0;
                own.Add(before + madeBy(std::clamp(oldest - running.begins, 0.0f, ends)), before + madeBy(ends), [&](long long number) {
                    const double amount = static_cast<double>(number) - before;
                    const float at = running.begins + (emitter.made.empty() ? static_cast<float>(amount / rate) : BornAt(emitter, static_cast<float>(amount), step));
                    if (!emitter.ownRateOnlyStill || SpeedAt(placement, at) <= emitter.movingSpeed) keep(static_cast<std::uint32_t>(number) & 0x3fffffffu, at, running.begins);
                });
            }

            if (emitter.perUnit > 0) {
                const float began = (std::max)(0.0f, -placement.flightFrom);
                Sum byWay;
                int loop = -1;
                std::uint32_t counting = 0;
                EachPace(placement, oldest, [&](float from, float until, float speed, std::uint32_t counted) {
                    if (loop < 0 || counted != counting) {
                        byWay = {0, emitter.startsWithOne && from <= began ? 0 : 1};
                        counting = counted;
                    }
                    if (loop < 0) loop = loops.RoundAt(from);
                    const bool jumps = !placement.flight && emitter.jumpSpeed > 0 && speed > emitter.jumpSpeed;
                    const double perSecond = speed < emitter.leastSpeed || jumps ? 0 : static_cast<double>(speed) * emitter.perUnit;
                    for (; loop < loops.count && perSecond > 0; ++loop) {
                        const Loops::Loop running = loops.At(loop);
                        const float starts = (std::max)(from, running.begins), ends = (std::min)({until, stop, running.begins + (std::min)(running.lasts, emitter.perUnitUntil)});
                        if (ends > starts) {
                            const double before = byWay.made;
                            byWay.Add(before + (std::clamp(oldest, starts, ends) - starts) * perSecond, before + (ends - starts) * perSecond, [&](long long number) {
                                const float at = starts + static_cast<float>((static_cast<double>(number) - before) / perSecond);
                                keep(0x40000000u | (counted & 0x3fffu) << 16 | (static_cast<std::uint32_t>(number) & 0xffffu), at, running.begins);
                            });
                        }
                        if (running.begins + running.lasts > until) break;
                    }
                });
            }

            made.full = count >= MostPerEmitter || (untilStopped && first > 0);
            const std::span kept(newest, static_cast<std::size_t>((std::min)(count, MostPerEmitter)));
            const auto older = [](const Born& a, const Born& b) { return a.at != b.at ? a.at < b.at : a.index < b.index; };
            if (!std::is_sorted(kept.begin(), kept.end(), older)) std::sort(kept.begin(), kept.end(), older);
            for (const Born& each : kept) {
                const float life = LifeOf(instance, each.index, each.loopTime);
                if (each.at + life + emitter.askedFor > now) made.births.push_back({each.index, each.at, each.loopTime, life});
            }
        }

        // Adds the beams of an emitter. The game keeps a running one lit (FParticleBeam2EmitterInstance::Tick and Spawn): each of
        // its beams is replaced as it dies, or, where it has a rate, at least one is alive and the rate's come on top while there
        // is room.
        void AddBeamBirths(const Instance& instance, std::vector<Birth>& births) {
            constexpr float ShortestLife = 0.01f;
            constexpr float LivesInStretch = 16;
            const Emitter& emitter = instance.emitter;
            const Placement& placement = instance.scene.placement;
            const float since = placement.age - emitter.askedFor;
            const float stop = (std::min)(StopsAt(emitter, placement), placement.age);
            // The engine takes a beam's rate without its scale.
            const float rate = FloatAt(emitter.rate, 0, 0);
            const int lit = rate > 0 && !emitter.alwaysOn ? 1 : emitter.beamCount;
            // Walked from the start of the stretch of time before the running one, so that the beams alive now are the same
            // whatever moment the clock came from.
            const float stretchLasts = LivesInStretch * (std::max)(LongestLife(emitter), ShortestLife);
            const int stretch = LivesUntilStopped(emitter, placement) ? 0 : (std::max)(0, static_cast<int>((stop - emitter.askedFor) / stretchLasts) - 1);
            const Loops loops(instance);
            double at = static_cast<double>(stretch) * stretchLasts;
            double sum = 0; // What the rate has made since.
            int next = 1;   // The whole number of it that makes the next beam.
            std::uint32_t index = static_cast<std::uint32_t>(stretch) << 12;
            std::array<double, MostBeams> dies{};
            int alive = 0;
            for (int loop = loops.RoundAt(static_cast<float>(at)); loop < loops.count; ++loop) {
                const auto [begins, lasts] = loops.At(loop);
                if (begins > stop) break;
                const double ends = static_cast<double>(begins) + lasts;
                at = (std::max)(at, static_cast<double>(begins));
                // The one born at this very moment counts, give or take a rounding: it takes over from the one that dies now.
                while (at < ends && at <= stop + Rounding) {
                    alive = static_cast<int>(std::remove_if(dies.begin(), dies.begin() + alive, [at](double end) { return end <= at; }) - dies.begin());
                    int wanted = lit - alive;
                    if (rate > 0 && sum >= next - Rounding) {
                        wanted = (std::max)(wanted, 1);
                        ++next;
                    }
                    for (; wanted > 0 && alive < emitter.beamCount; --wanted, ++index) {
                        const float born = (std::min)(static_cast<float>(at), stop);
                        const float life = LifeOf(instance, index, born - begins);
                        dies[static_cast<std::size_t>(alive++)] = at + (std::max)(life, ShortestLife);
                        if (at + life > since + Rounding) births.push_back({index, born, born - begins, life});
                    }
                    double until = (std::min)(ends, *std::min_element(dies.begin(), dies.begin() + alive));
                    if (rate > 0) until = (std::min)(until, at + (next - sum) / rate);
                    sum += (until - at) * rate;
                    at = until;
                }
            }
        }

        bool Shows(const Instance& instance) {
            if (!instance.scene.Runs(instance.emitter)) return false;
            if (!instance.emitter.channels) return true;
            const Relation relation = instance.scene.relation;
            const auto bit = relation == Relation::Owner ? Channel::Owner : relation == Relation::Friendly ? Channel::Friendly : Channel::Enemy;
            return (instance.emitter.channels & static_cast<std::uint8_t>(bit)) != 0;
        }

        // The game hasn't said yet where the beams of this emitter end, or those of one its particles sit at the ends of.
        bool EndsNowhere(const Instance& instance) {
            if (instance.scene.placement.target != Vec3{}) return false;
            const auto given = [](const Emitter& beam) { return beam.kind == Kind::Beam && beam.reaches == Emitter::Reaches::Given; };
            if (given(instance.emitter)) return true;
            return std::any_of(instance.emitter.starts.begin(), instance.emitter.starts.end(), [&](const auto& start) {
                const auto* on = std::get_if<Emitter::OnOther>(&start);
                return on && on->emitter >= 0 && given(instance.scene.system.emitters[static_cast<std::size_t>(on->emitter)]);
            });
        }

        // Adds the particles an emitter makes where another's are born, die or meet the map, as the engine's event modules do
        // (FParticleEmitterInstance::ForceSpawn). It takes the place the event says for one in its own space, whatever the
        // other's: the clouds at the end of Seris's beam, made for the world in the axes of her hands, the game shows nobody.
        void AddAnswers(const Instance& instance, const Emitter::Answered& answered, std::vector<Birth>& births) {
            constexpr int MostEach = 32;
            const Emitter& emitter = instance.emitter;
            const Scene& scene = instance.scene;
            const float now = scene.placement.age;
            const Loops loops(instance);
            for (std::size_t s = 0; s < scene.system.emitters.size(); ++s) {
                const Instance source = InstanceOf(scene, s);
                if (source.index == instance.index || !Raises(source.emitter, answered)) continue;
                for (const Birth& birth : BirthsOf(source)) {
                    const auto happened = HappenedTo(source, birth, answered.moment, scene.madeUntil);
                    if (!happened || happened->at > scene.madeUntil) continue;
                    Random counted(scene.placement.seed ^ 0x3c6ef372u, source.emitter.number, birth.index);
                    const int count = std::clamp(static_cast<int>(std::lround(counted.Float(answered.count, birth.loopTime, 1))), 0, MostEach);
                    const Motion from{happened->motion.at, Times(happened->motion.velocity, counted.Vector(answered.velocityShare, birth.loopTime, {}))};
                    const float loopTime = loops.TimeAt(happened->at);
                    for (int each = 0; each < count; ++each) {
                        const std::uint32_t index = birth.index * 2654435761u + static_cast<std::uint32_t>(each) + source.emitter.number;
                        const float life = LifeOf(instance, index, loopTime);
                        if (happened->at + life + emitter.askedFor > now) births.push_back({index, happened->at, loopTime, life, from});
                    }
                }
            }
        }

        // Gives each of an emitter's particles the one it goes along with, and its life: the engine pairs the two lists by their
        // order, which for emitters that make theirs alike comes to those of the same number.
        void FollowLeaders(const Instance& instance, std::vector<Birth>& births) {
            const std::vector<Birth>& leaders = BirthsOf(AskedOf(instance.scene, instance.emitter.follows));
            const float now = instance.scene.placement.age;
            std::ptrdiff_t before = 0;
            for (Birth& birth : births) {
                auto leader = std::find_if(leaders.begin(), leaders.end(), [&](const Birth& each) { return each.index == birth.index; });
                if (leader == leaders.end()) {
                    auto left = before;
                    leader = std::find_if(leaders.begin(), leaders.end(), [&](const Birth& each) { return each.DiesAt() > now && left-- == 0; });
                }
                ++before;
                if (leader == leaders.end()) continue;
                birth.leader = static_cast<int>(leader - leaders.begin());
                birth.born = leader->born;
                birth.life = leader->life;
                birth.ends = leader->ends;
            }
        }

        const std::vector<Birth>& BirthsOf(const Instance& instance) {
            Frame::Made& made = instance.scene.MadeBy(instance.index);
            if (made.known) return made.births;
            // Known from here on, so that emitters which answer each other come to an end.
            made.known = true;
            made.full = false;
            made.births.clear();
            made.meetings.clear();
            if (!Shows(instance) || EndsNowhere(instance)) return made.births;
            if (instance.emitter.kind == Kind::Beam)
                AddBeamBirths(instance, made.births);
            else
                AddOwnBirths(instance, made);
            for (const Emitter::Answered& answered : instance.emitter.answers)
                AddAnswers(instance, answered, made.births);
            if (instance.emitter.follows >= 0) FollowLeaders(instance, made.births);
            if (const auto* world = CollidesWith(instance))
                for (Birth& birth : made.births)
                    if (birth.leader < 0) MeetMapOnce(instance, *world, birth);
            return made.births;
        }

        bool Moves(const Placement& placement) {
            return placement.flight || placement.carriedBy || placement.targetBy;
        }

        // Which of an effect's emitters have their particles meet the map, a bit each.
        std::uint64_t MeetingNow(const Scene& scene) {
            std::uint64_t meeting = 0;
            for (std::size_t e = 0; scene.world && e < scene.system.emitters.size(); ++e)
                if (CollidesWith(InstanceOf(scene, e))) meeting |= std::uint64_t{1} << e % 64;
            return meeting;
        }

        // Makes an effect's particles up to a moment from now. False where one's place among the others counts, which more of
        // them would change.
        bool MakeAhead(Scene& scene, KeptParticles::Kept& kept) {
            constexpr float LeastAhead = 0.15f, MostAhead = 0.35f;
            const auto& emitters = scene.system.emitters;
            if (std::any_of(emitters.begin(), emitters.end(), [](const Emitter& emitter) { return emitter.kind == Kind::Beam || emitter.follows >= 0; })) return false;
            // Not all effects' at once, for a picture to have only a few to make.
            kept.from = scene.placement.age;
            kept.until = kept.from + LeastAhead + (MostAhead - LeastAhead) * Random(scene.placement.seed, 0x9b05688cu, 0).Next();
            kept.made.resize(emitters.size());
            for (Frame::Made& made : kept.made)
                made.known = false;

            scene.made = &kept.made;
            scene.madeUntil = kept.until;
            for (std::size_t e = 0; e < emitters.size(); ++e) {
                BirthsOf(InstanceOf(scene, e));
                if (kept.made[e].full) return false;
            }
            for (std::size_t e = 0; e < emitters.size(); ++e) {
                const Instance instance = InstanceOf(scene, e);
                for (Birth& birth : kept.made[e].births)
                    birth.start = StartOf(instance, birth, scene.now, kept.from, RandomOf(instance, birth));
            }
            return true;
        }

        // Has an effect take its particles from those kept of it, from the second picture on that has it as it is.
        void TakeKept(Scene& scene, const Placement& given, KeptParticles::Kept& kept) {
            const float now = scene.placement.age;
            const std::uint64_t meeting = MeetingNow(scene);
            // Its particles start and fly by none of these.
            kept.placement.age = given.age;
            kept.placement.fade = given.fade;
            kept.placement.told = given.told;
            if (kept.system != &scene.system || kept.level != scene.level || kept.world != scene.world || kept.meeting != meeting || kept.placement != given) {
                kept.system = &scene.system;
                kept.level = scene.level;
                kept.world = scene.world;
                kept.meeting = meeting;
                kept.placement = given;
                kept.until = -Never;
                kept.cantKeep = false;
                return;
            }

            if (!kept.cantKeep && (now < kept.from || now > kept.until)) kept.cantKeep = !MakeAhead(scene, kept);
            scene.made = kept.cantKeep ? &scene.frame.made : &kept.made;
            scene.madeUntil = kept.cantKeep ? now : kept.until;
        }

        // Has an effect that moves find what the picture before knew of the particles it left behind.
        void TakeLeft(Scene& scene, const Placement& given, KeptParticles::Kept& kept) {
            kept.leftBefore.swap(kept.left);
            kept.left.clear();
            scene.leaving = &kept;
            const Placement& before = kept.placement;
            if (kept.system == &scene.system && kept.world == scene.world && before.seed == given.seed && before.scale == given.scale && before.stretch == given.stretch && before.lens == given.lens) return;
            kept.leftBefore.clear();
            kept.system = &scene.system;
            kept.world = scene.world;
            kept.placement = given;
            kept.until = -Never;
        }

        // ---- Beams ----

        // Where the game's end for the beams was `time` seconds into the effect.
        Vec3 TargetAt(const Placement& placement, float time) {
            if (!placement.targetBy) return placement.target;
            const Stretch on = StretchAt(*placement.targetBy, placement.age - time);
            return placement.target + on.from->at + (on.to->at - on.from->at) * on.share - placement.targetBy->now.at;
        }

        Random BeamRandom(const Instance& instance, const Birth& birth) {
            return Random(instance.scene.placement.seed ^ 0x68e31da4u, instance.emitter.number, birth.index);
        }

        struct BeamEnds {
            Vec3 source;
            Vec3 target;
        };

        // Where in the world a beam runs from and to at a moment.
        BeamEnds BeamEndsAt(const Instance& instance, const Birth& birth, float at, Random& own) {
            using Reaches = Emitter::Reaches;
            const Emitter& emitter = instance.emitter;
            const auto placeOf = [&](const Emitter::BeamEnd& end) {
                const Basis axes = instance.scene.At(end.stays ? birth.born : at);
                return axes.at + axes.ToWorld(own.Vector(end.at, 0, {}));
            };

            const Vec3 source = placeOf(emitter.beamSource) + own.Vector(emitter.beamSource.added, 0, {});
            Vec3 target;
            if (emitter.reaches == Reaches::Given)
                target = TargetAt(instance.scene.placement, emitter.beamTarget.stays ? birth.born : at);
            else if (emitter.reaches == Reaches::Own)
                target = placeOf(emitter.beamTarget);
            else
                target = source + Normal(instance.scene.At(at).x, {1, 0, 0}) * emitter.beamAhead;
            return {source, target + own.Vector(emitter.beamTarget.added, 0, {})};
        }

        Motion SourceAt(const Instance& instance, const Birth& birth, float at) {
            if (instance.emitter.kind == Kind::Beam) {
                // The engine keeps a beam's particle at its target (UParticleModuleTypeDataBeam2::Update).
                Random own = BeamRandom(instance, birth);
                return {BeamEndsAt(instance, birth, at, own).target, {}};
            }
            Random random = RandomOf(instance, birth);
            return MotionAt(instance, birth, at, random);
        }

        // The points of a beam from `source` along `way`, as the engine draws one (FDynamicBeam2EmitterData's FillVertexData_NoNoise
        // and FillData_Noise): the image runs from its source to its target.
        void AddBeam(const Instance& instance, Vec3 source, Vec3 way, float age, const Particle& particle, Random own) {
            const Emitter& emitter = instance.emitter;
            const auto& noise = emitter.noise;
            const float length = Length(way);
            const int drawn = noise.fewest + static_cast<int>(own.Next() * static_cast<float>(noise.points - noise.fewest));
            const int pushed = noise.each > 0 ? (std::min)(drawn, static_cast<int>(length / noise.each)) : drawn;
            const float shortened = noise.each > 0 ? FloatAt(noise.shortScale, static_cast<float>(pushed) / static_cast<float>(drawn), 1) : 1;
            const float push = shortened * FloatAt(noise.rangeScale, particle.lived, 1);
            const auto jump = static_cast<std::uint32_t>(noise.lasts > 0 ? age / noise.lasts : 0);
            const auto pushAt = [&](int point) {
                Random jumped(own.state, jump, static_cast<std::uint32_t>(point));
                return instance.scene.now.ToWorld(jumped.Vector(noise.range, static_cast<float>(point) / static_cast<float>(drawn + 1), {})) * push;
            };

            // UParticleModuleTypeDataBeam2::Update.
            const Basis& axes = instance.scene.now;
            const auto tangentOf = [&](const Emitter::BeamEnd& end, const Vec3& turned) {
                const Vec3 own = VectorAt(end.tangent, 0, {});
                const Vec3 tangent = instance.scene.placement.beamsTurn && end.tangent.Present() ? turned : Length(own) > 0 ? axes.ToWorld(own) : axes.x;
                return tangent * FloatAt(end.strength, 0, 0);
            };
            const bool curved = emitter.beamPieces > 0;
            // TgBeamHelper::UpdateTangents.
            constexpr float Leaves = 30, Reaches = 5;
            const Vec3 leaves = curved ? tangentOf(emitter.beamSource, axes.x * Leaves) : Vec3{}, reaches = curved ? tangentOf(emitter.beamTarget, way * (Reaches / length)) : Vec3{};
            const int pieces = noise.points > 0 ? pushed + 1 : (std::max)(emitter.beamPieces, 1);
            const float grown = emitter.beamSpeed > 0 ? (std::min)(age * emitter.beamSpeed / length, 1.0f) : 1;
            float along = 0;
            for (int i = 0; i <= pieces && (i == 0 || along < grown); ++i) {
                along = (std::min)(static_cast<float>(i) / static_cast<float>(pieces), grown);
                const float left = 1 - along;
                Vec3 at = curved ? source + way * (along * along * (3 - 2 * along)) + leaves * (along * left * left) - reaches * (along * along * left) : source + way * along;
                if (i > 0 && i <= pushed) at = at + pushAt(i - 1);
                const float u = noise.points > 0 ? static_cast<float>(i) / static_cast<float>(noise.points) : emitter.tileDistance > 0 ? along * length / emitter.tileDistance : along;
                const float halfWidth = particle.size.x * instance.scene.scale.x * (emitter.tapers ? FloatAt(emitter.taper, along, 1) * FloatAt(emitter.taperScale, along, 1) : 1);
                instance.scene.frame.points.push_back({at, halfWidth, u, particle.color, particle.dynamic});
            }
        }

        void AddBeams(const Instance& instance, Batch batch) {
            Frame& frame = instance.scene.frame;
            const float now = instance.scene.placement.age;
            for (const Birth& birth : BirthsOf(instance)) {
                const auto particle = Evaluate(instance, birth, now, nullptr);
                if (!particle) continue;
                Random own = BeamRandom(instance, birth);
                const auto [source, target] = BeamEndsAt(instance, birth, now, own);
                const Vec3 way = target - source;
                if (Length(way) < 1) continue;
                batch.first = static_cast<std::uint32_t>(frame.points.size());
                AddBeam(instance, source, way, now - birth.born, *particle, own);
                batch.count = static_cast<std::uint32_t>(frame.points.size()) - batch.first;
                batch.origin = source + way * 0.5f;
                frame.batches.push_back(batch);
            }
        }

        // ---- What is drawn of them ----

        // Takes a particle to where the eye sees it drawn, faded by how far away that is. False for one the eye sees nothing of.
        bool SeenFrom(const Instance& instance, Vec3 eye, Particle& particle) {
            const Emitter& emitter = instance.emitter;
            if (particle.towardEye != 0) {
                const Vec3 toEye = eye - particle.at;
                const float away = Length(toEye);
                // The engine throws what would reach the eye far out of sight.
                if (away <= std::abs(particle.towardEye)) return false;
                particle.at = particle.at + toEye * (particle.towardEye / away);
            }

            // A lens effect is made to be seen from close up.
            if ((!emitter.nearCulled && !emitter.farCulled) || instance.scene.placement.foreground) return true;
            // As the engine fades one: by the squares of its distances (UpdateParticleDistanceCulling).
            constexpr float Least = 5.0f / 255;
            const auto shareOf = [](float at, float none, float all) { return (at * at - none * none) / (all * all - none * none); };
            const float away = Length(eye - particle.at);
            float seen = 1;
            if (emitter.nearCulled && away <= emitter.nearCull) return false;
            if (emitter.farCulled && away >= emitter.farCull) return false;
            if (emitter.nearCulled && away < emitter.nearFade) seen *= shareOf(away, emitter.nearCull, emitter.nearFade);
            if (emitter.farCulled && away > emitter.farFade) seen *= shareOf(away, emitter.farCull, emitter.farFade);
            particle.color[3] *= seen;
            return seen >= Least;
        }

        // What a sprite goes by in its emitter's order, the greatest first (FDynamicSpriteEmitterDataBase::SortSpriteParticles).
        float OrderKey(Emitter::Order order, const Eye& eye, const Particle& particle) {
            switch (order) {
                case Emitter::Order::Deepest:
                    return Dot(particle.at - eye.at, eye.ahead);
                case Emitter::Order::Farthest:
                    return Length(particle.at - eye.at);
                case Emitter::Order::MostLived:
                    return particle.lived;
                case Emitter::Order::LeastLived:
                    return -particle.lived;
                case Emitter::Order::Born:
                    break;
            }
            return 0;
        }

        // Lays the sprites of Frame::placing, the last ones of the frame, out in their order and leaves the first `most`, all with
        // 0. Those that go by the same keep theirs.
        void PlaceInOrder(Frame& frame, int most) {
            std::sort(frame.placing.begin(), frame.placing.end(), [](const Frame::Placing& a, const Frame::Placing& b) { return a.key != b.key ? a.key > b.key : a.sprite < b.sprite; });
            const std::size_t others = frame.sprites.size() - frame.placing.size();
            if (most > 0 && frame.placing.size() > static_cast<std::size_t>(most)) frame.placing.resize(static_cast<std::size_t>(most));
            frame.placed.clear();
            for (const Frame::Placing& each : frame.placing)
                frame.placed.push_back(frame.sprites[each.sprite]);
            frame.sprites.resize(others);
            frame.sprites.insert(frame.sprites.end(), frame.placed.begin(), frame.placed.end());
        }

        // Whether a particle is of the share its emitter draws, as its number tells.
        bool IsDrawn(const Emitter& emitter, const Birth& birth) {
            const auto before = static_cast<float>(birth.index & CountedBits);
            return std::floor((before + 1) * emitter.shareDrawn) != std::floor(before * emitter.shareDrawn);
        }

        Sprite SpriteOf(const Instance& instance, const Particle& particle) {
            const Emitter& emitter = instance.emitter;
            const Vec3 size = Times(particle.size, instance.scene.scale);
            Sprite sprite;
            sprite.at = particle.at;
            sprite.width = size.x;
            sprite.height = emitter.rectangle ? size.y : emitter.mirrorsBySides ? std::copysign(size.x, size.y) : size.x;
            sprite.rotation = particle.rotation;
            sprite.color = particle.color;
            sprite.dynamic = particle.dynamic;
            sprite.frame = particle.frame;
            sprite.nextFrame = particle.nextFrame;
            sprite.frameBlend = particle.frameBlend;
            sprite.facing = emitter.facing;
            sprite.step = particle.step;
            const auto lockOf = [&](Vec3 axis) { return emitter.localSpace ? Normal(instance.scene.now.ToWorld(axis), {}) : axis; };
            sprite.lockUp = lockOf(emitter.lockUp);
            sprite.lockRight = lockOf(emitter.lockRight);
            return sprite;
        }

        // A turn about an axis of a unit.
        struct Spin {
            Vec3 axis{1, 0, 0};
            float cosine = 1, sine = 0;
            Vec3 operator()(Vec3 v) const {
                return v * cosine + Cross(axis, v) * sine + axis * (Dot(axis, v) * (1 - cosine));
            }
        };

        // The shortest turn from one direction to another (FQuatFindBetween), none to or from nowhere.
        Spin Between(Vec3 from, Vec3 to) {
            constexpr float Least = 1e-4f;
            const Vec3 across = Cross(from, to);
            const float sine = Length(across), cosine = Dot(from, to);
            if (sine >= Least) return {across * (1 / sine), cosine, sine};
            if (cosine > -Least) return {};
            const Vec3 beside = std::abs(to.z) > (std::max)(std::abs(to.x), std::abs(to.y)) ? Vec3{1, 0, 0} : Vec3{0, 0, 1};
            return {Normal(beside - to * Dot(beside, to), {}), -1, 0};
        }

        // The axes of a particle's mesh as its emitter turns it: the world's where `inWorld`, else those of its emitter's space.
        std::array<Vec3, 3> MeshAxes(const Instance& instance, const Particle& particle, bool inWorld) {
            using By = Emitter::MeshTurn::By;
            constexpr Vec3 X{1, 0, 0}, Up{0, 0, 1};
            const Emitter::MeshTurn& turn = instance.emitter.meshTurn;
            const Scene& scene = instance.scene;
            std::array<Vec3, 3> axes{X, Vec3{0, 1, 0}, Up};
            const auto apply = [&axes](const auto& by) {
                for (Vec3& axis : axes)
                    axis = by(axis);
            };

            if (turn.by == By::Rotation || turn.by == By::Modules) {
                apply(Turn(particle.meshTurns));
                return axes;
            }

            const Vec3 toEye = scene.eye ? Normal(scene.eye->at - particle.at, X) : X;
            Vec3 ahead = toEye;
            if (turn.by == By::Axis || turn.by == By::AxisToEye)
                ahead = turn.axis;
            else if (turn.by == By::Way || turn.by == By::WayToEye)
                ahead = Normal(inWorld && instance.emitter.localSpace ? scene.now.ToWorld(particle.velocity) : particle.velocity, {});
            const Spin pointed = Between(X, ahead);
            apply(pointed);
            if (turn.by == By::Way) return axes;
            if (turn.by == By::EyeUpright || turn.by == By::AxisToEye || turn.by == By::WayToEye) {
                const Vec3 wanted = turn.by == By::EyeUpright ? Up : toEye;
                apply(Between(pointed(turn.top), Normal(wanted - ahead * Dot(wanted, ahead), {})));
            }
            const Vec3 about = turn.by == By::Axis || turn.rolls ? ahead : toEye;
            if (about != Vec3{}) apply(Spin{about, std::cos(particle.rotation), std::sin(particle.rotation)});
            return axes;
        }

        MeshParticle MeshOf(const Instance& instance, const Particle& particle) {
            using By = Emitter::MeshTurn::By;
            const Emitter& emitter = instance.emitter;
            const Scene& scene = instance.scene;
            const By by = emitter.meshTurn.by;
            // The engine takes one that looks to the eye out of the effect's axes, and so out of its size. It leaves any in the
            // world out of a lens, and of the effect's size with it.
            const bool inWorld = !emitter.localSpace || by == By::Eye || by == By::EyeUpright || by == By::WayToEye;
            const Vec3 size = !emitter.localSpace && scene.placement.lens == 1 ? Times(particle.size, scene.scale) : particle.size;
            const std::array<Vec3, 3> axes = MeshAxes(instance, particle, inWorld);
            const auto columnOf = [&](Vec3 axis, float length) { return (inWorld ? axis : scene.now.ToWorld(axis)) * length; };
            const Vec3 columns[4] = {columnOf(axes[0], size.x), columnOf(axes[1], size.y), columnOf(axes[2], size.z), particle.at};
            MeshParticle mesh;
            for (int column = 0; column < 4; ++column) {
                mesh.transform[0][column] = columns[column].x;
                mesh.transform[1][column] = columns[column].y;
                mesh.transform[2][column] = columns[column].z;
            }
            mesh.color = particle.color;
            mesh.dynamic = particle.dynamic;
            return mesh;
        }

        // Ends a ribbon at where its emitter is and lays its image along it, from its newest point. False where nothing is left.
        bool FinishRibbon(const Instance& instance, std::uint32_t first) {
            const Emitter& emitter = instance.emitter;
            const Placement& placement = instance.scene.placement;
            std::vector<StripPoint>& points = instance.scene.frame.points;
            // The newest point stays with the emitter, as the game's trail is tied to its source.
            if (points.size() > first && placement.age < placement.activeFor) {
                StripPoint tied = points.back();
                tied.at = instance.scene.now.at;
                if (emitter.spreads == Emitter::Spreads::ByEffect) tied.up = instance.scene.now.z;
                points.push_back(tied);
            }
            if (emitter.trailLimit > 1 && points.size() - first > static_cast<std::size_t>(emitter.trailLimit)) points.erase(points.begin() + first, points.end() - emitter.trailLimit);
            const auto count = static_cast<std::uint32_t>(points.size()) - first;
            if (count < 2) {
                points.resize(first);
                return false;
            }

            float along = 0;
            for (std::uint32_t i = count - 1; i-- > 0;) {
                StripPoint& point = points[first + i];
                along += Length(points[first + i + 1].at - point.at);
                point.u = along;
            }
            const float repeats = emitter.tileDistance > 0 ? emitter.tileDistance : along;
            for (std::uint32_t i = 0; i < count && repeats > 0; ++i)
                points[first + i].u /= repeats;
            return true;
        }

    } // namespace

    // The particle's colour through its material's, never below zero; white when the material reads it as numbers.
    std::array<float, 4> FallbackColor(const System& system, const Emitter& emitter, std::array<float, 4> color) {
        const auto& tint = emitter.material >= 0 ? system.materials[static_cast<std::size_t>(emitter.material)].tint : std::array<float, 3>{1, 1, 1};
        if (emitter.colorIsData) color = {1, 1, 1, color[3]};
        for (int c = 0; c < 4; ++c)
            color[c] = (std::max)(color[c] * (c < 3 ? tint[c] : 1), 0.0f);
        return color;
    }

    namespace {
        // Gives a vector's axes the values of others that go with them (EDistributionVectorLockFlags).
        void Lock(int which, float* axes) {
            constexpr int XY = 1, XZ = 2, YZ = 3, XYZ = 4;
            if (which == XY || which == XYZ) axes[1] = axes[0];
            if (which == XZ || which == XYZ) axes[2] = axes[0];
            if (which == YZ) axes[2] = axes[1];
        }
    } // namespace

    void Curve::At(float time, const Numbers& numbers, float* out) const {
        const std::size_t chunk = Chunk();
        const std::size_t entries = values.size() / chunk;
        if (!entries) {
            std::fill_n(out, width, 0.0f);
            return;
        }

        const float t = (std::max)(0.0f, (time - start) * scale);
        const std::size_t i = (std::min)(static_cast<std::size_t>(t), entries - 1);
        const float mix = i + 1 < entries ? t - static_cast<float>(i) : 0;
        const float* a = &values[i * chunk];
        const float* b = &values[(std::min)(i + 1, entries - 1) * chunk];
        const auto valueAt = [&](std::size_t entry) { return a[entry] + (b[entry] - a[entry]) * mix; };
        if (op == 1 || op == 3) {
            const std::size_t end = op == 3 && numbers[0] > 0.5f ? width : 0;
            for (std::size_t c = 0; c < width; ++c)
                out[c] = valueAt(end + c);
            return;
        }

        // The first axis's number says which of two ranges, and what is left of it where in that one.
        Numbers within = numbers;
        std::size_t range = 0;
        if (op == EitherRange) {
            const bool second = numbers[0] > 0.5f;
            range = second ? chunk / 2 : 0;
            within[0] = numbers[0] * 2 - (second ? 1.0f : 0.0f);
        }
        float low[3]{}, high[3]{};
        for (std::size_t c = 0; c < width; ++c) {
            low[c] = valueAt(range + c);
            high[c] = valueAt(range + width + c);
        }
        // Either the ends of the ranges go together, each in its own way, or the values drawn from them.
        constexpr int LocksEnds = 0x80, Which = 7;
        const bool locks = width == 3 && lock != 0;
        if (locks && (lock & LocksEnds)) {
            Lock(lock & Which, low);
            Lock(lock >> 3 & Which, high);
        }
        for (std::size_t c = 0; c < width; ++c)
            out[c] = low[c] + (high[c] - low[c]) * within[c];
        if (locks && !(lock & LocksEnds)) Lock(lock & Which, out);
    }

    bool Over(const System& system, float age, float activeFor) {
        if (system.decal) return age >= (system.decal->lifetime > 0 ? system.decal->lifetime : activeFor + system.decal->fadeOut);
        const bool stops = activeFor < PlaysOut;
        if (age > system.longest + (stops ? activeFor : 0)) return true;
        // On the emitters' own clock, as Simulate runs them, their loops held back as long as the system's delay can.
        const float ahead = system.warmup;
        const float now = age + ahead;
        for (const auto& emitter : system.emitters) {
            // What Simulate draws none of, or no more once the effect stops.
            if (emitter.unseen || (stops && age >= activeFor && emitter.killOnDeactivate)) continue;
            if (emitter.endless && stops && age < activeFor) return false;
            // An effect that stops spawns until then, as Simulate does: Bewitching Evie's AlwaysOn bubbles all match long.
            const float spawning = stops ? (std::min)(LastSpawn(system, emitter, system.delay), activeFor + ahead) : OneOffSpawning(system, emitter, system.delay);
            if (now < spawning + LongestLife(emitter)) return false;
        }
        return true;
    }

    std::optional<Bounds> BoundsOf(const System& system, const Placement& placement) {
        if (!system.box) return std::nullopt;
        const Basis here = BasisAt(placement, placement.age);
        const auto [low, high] = *system.box;
        // Some of the game's boxes have an axis the wrong way round.
        const Vec3 half{std::abs(high.x - low.x) / 2, std::abs(high.y - low.y) / 2, std::abs(high.z - low.z) / 2};
        const auto reach = [&half](float x, float y, float z) { return std::abs(x) * half.x + std::abs(y) * half.y + std::abs(z) * half.z; };
        return Bounds{here.at + here.ToWorld((low + high) * 0.5f), {reach(here.x.x, here.y.x, here.z.x), reach(here.x.y, here.y.y, here.z.y), reach(here.x.z, here.y.z, here.z.z)}};
    }

    bool HasOwnersSide(const System& system) {
        return std::any_of(system.emitters.begin(), system.emitters.end(), [](const Emitter& emitter) { return emitter.channels & static_cast<std::uint8_t>(Channel::Owner); });
    }

    bool RunsOut(const System& system) {
        return std::none_of(system.emitters.begin(), system.emitters.end(), [](const Emitter& emitter) { return emitter.loops <= 0 || emitter.endless; });
    }

    bool ReachesTarget(const System& system) {
        return std::any_of(system.emitters.begin(), system.emitters.end(), [](const Emitter& emitter) { return emitter.kind == Kind::Beam && emitter.reaches == Emitter::Reaches::Given; });
    }

    float WayNeeded(const System& system) {
        constexpr float Longest = 6;
        float needed = 0;
        for (const Emitter& emitter : system.emitters) {
            const bool startsByWay = std::any_of(emitter.starts.begin(), emitter.starts.end(), [](const auto& start) {
                const auto* velocity = std::get_if<Emitter::Velocity>(&start);
                return std::holds_alternative<Emitter::ParentVelocity>(start) || (velocity && velocity->inWorld);
            });
            const bool stays = emitter.kind == Kind::Beam ? emitter.beamSource.stays || emitter.beamTarget.stays : !emitter.localSpace;
            if (emitter.perUnit > 0 || emitter.ownRateOnlyStill || startsByWay || stays) needed = (std::max)(needed, LongestLife(emitter) + emitter.askedFor);
        }
        return (std::min)(needed, Longest);
    }

    std::unique_ptr<KeptParticles::Kept, KeptParticles::GiveBack> KeptParticles::Take(const System& system, const Placement& placement) {
        if (Moves(placement) && !system.collides) return nullptr;
        Kept& kept = kept_[Hash(placement.seed ^ Hash(static_cast<std::uint32_t>(placement.system))) % kept_.size()];
        return std::unique_ptr<Kept, GiveBack>(kept.taken.exchange(true, std::memory_order_acquire) ? nullptr : &kept);
    }

    void KeptParticles::Clear() {
        kept_ = std::vector<Kept>(kept_.size());
    }

    void Simulate(const System& system, const Placement& given, const Eye* eye, Frame& frame, KeptParticles* kept) {
        // The emitters' clock runs ahead of the effect's age by the system's warm-up. Whatever is born before the effect
        // began is born where it began. The system's delay is each effect's own between the system's two.
        Placement started;
        const float ahead = system.warmup;
        const float systemDelay = system.delayLow + (system.delay - system.delayLow) * Random(given.seed, 0x51ed270bu, 0).Next();
        if (ahead != 0) {
            started = given;
            started.age += ahead;
            if (started.activeFor < PlaysOut) started.activeFor += ahead;
            started.flightFrom -= ahead;
        }
        const Placement& placement = ahead != 0 ? started : given;
        const float now = placement.age;
        // An owner is on their own team: a system with nothing of its own for them shows them its friendly side, as Khan's held shield does.
        const Relation relation = placement.relation == Relation::Owner && !HasOwnersSide(system) ? Relation::Friendly : placement.relation;
        const auto world = system.collides ? ShotFlight::WorldCollision() : nullptr;
        const Basis here = BasisAt(placement, now);
        const Vec3 scale = placement.lens == 1 ? placement.stretch * placement.scale : Vec3{Length(here.x), Length(here.y), Length(here.z)} * placement.scale;
        // UParticleSystemComponent::DetermineLODLevelForLocation, which the game asks every quarter second.
        const float distance = system.keepsStartingLevel && placement.startedAway >= 0 ? placement.startedAway : eye ? Length(here.at - eye->at) : 0;
        const auto level = std::ranges::find_if(system.farther, [distance](float from) { return from > distance; }) - system.farther.begin();
        Scene scene{system, placement, eye, frame, &frame.made, now, relation, systemDelay, world.get(), here, scale, static_cast<int>(level)};

        if (frame.made.size() < system.emitters.size()) frame.made.resize(system.emitters.size());
        for (Frame::Made& made : frame.made)
            made.known = false;
        const auto holding = kept ? kept->Take(system, given) : nullptr;
        if (holding) (Moves(given) ? TakeLeft : TakeKept)(scene, given, *holding);

        for (std::size_t e = 0; e < system.emitters.size(); ++e) {
            const Instance instance = InstanceOf(scene, e);
            const Emitter& emitter = instance.emitter;
            if (emitter.unseen || !Shows(instance) || EndsNowhere(instance)) continue;
            if (emitter.killOnDeactivate && now >= placement.activeFor) continue;
            Batch batch{&system, static_cast<int>(e), here.at};
            batch.macroAt = here.at + here.ToWorld(emitter.macroAt);
            batch.macroRadius = emitter.macroRadius;
            if (emitter.kind == Kind::Beam) {
                AddBeams(instance, batch);
                continue;
            }

            const auto drawn = [&frame, &emitter] { return static_cast<std::uint32_t>(emitter.kind == Kind::Mesh ? frame.meshes.size() : emitter.kind == Kind::Ribbon ? frame.points.size() : frame.sprites.size()); };
            batch.first = drawn();
            const bool ordered = eye && emitter.kind == Kind::Sprite && emitter.order != Emitter::Order::Born;
            frame.placing.clear();
            for (const Birth& birth : BirthsOf(instance)) {
                if (emitter.shareDrawn < 1 && !IsDrawn(emitter, birth)) continue;
                auto particle = Evaluate(instance, birth, now, eye);
                if (!particle) continue;
                if (emitter.kind == Kind::Ribbon) {
                    const Vec3 up = emitter.spreads == Emitter::Spreads::ByEffect ? scene.At(birth.born).z : emitter.spreads == Emitter::Spreads::Upright ? Vec3{0, 0, 1} : Vec3{};
                    frame.points.push_back({particle->at, particle->size.x * scale.x, 0, particle->color, particle->dynamic, up});
                    continue;
                }
                const float key = ordered ? OrderKey(emitter.order, *eye, *particle) : 0;
                if (eye && !SeenFrom(instance, eye->at, *particle)) continue;
                if (emitter.kind == Kind::Mesh) {
                    frame.meshes.push_back(MeshOf(instance, *particle));
                    continue;
                }
                if (ordered) frame.placing.push_back({key, static_cast<std::uint32_t>(frame.sprites.size())});
                frame.sprites.push_back(SpriteOf(instance, *particle));
            }
            if (ordered) PlaceInOrder(frame, emitter.mostDrawn);
            // The engine draws an emitter's meshes from its last particle to its first.
            if (emitter.kind == Kind::Mesh) std::reverse(frame.meshes.begin() + batch.first, frame.meshes.end());
            if (emitter.kind == Kind::Ribbon && !FinishRibbon(instance, batch.first)) continue;
            batch.count = drawn() - batch.first;
            if (batch.count) frame.batches.push_back(batch);
        }
    }
} // namespace MatchLedger::Effects
