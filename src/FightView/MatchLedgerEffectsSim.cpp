#include "FightView/MatchLedgerEffectsInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

namespace MatchLedger::Effects {
    namespace {
        using Detail::Dot;
        using Detail::EndlessLife;
        using Detail::FloatAt;
        using Detail::LastSpawn;
        using Detail::Length;
        using Detail::LivesUntilStopped;
        using Detail::LongestLife;
        using Detail::MostBeams;
        using Detail::Never;
        using Detail::OneOffSpawning;
        using Detail::StopsAt;
        using Detail::Tau;
        using Detail::Turn;
        using Detail::VectorAt;
        using Detail::LifeIntegralSteps;
        using Detail::operator+;
        using Detail::operator-;
        using Detail::operator*;

        // Newest first, so the oldest of a long-lived emitter go. The game's own room for an emitter's vertices
        // (MaxParticleVertexMemory) ends a little above.
        constexpr int MostPerEmitter = 480;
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
        };

        Vec3 Times(Vec3 a, Vec3 b) {
            return {a.x * b.x, a.y * b.y, a.z * b.z};
        }

        Vec3 Cross(Vec3 a, Vec3 b) {
            return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        }

        Vec3 Normal(Vec3 a, Vec3 otherwise) {
            const float length = Length(a);
            return length > 1e-6f ? a * (1 / length) : otherwise;
        }

        // An emitter's axes: x along where it faces or flies, y to its right and z up, as the game's rotations make them, each
        // as long as the placement stretches it.
        struct Basis {
            Vec3 at, x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1}, velocity;
            Vec3 ToWorld(Vec3 local) const {
                return x * local.x + y * local.y + z * local.z;
            }

            Vec3 ToLocal(Vec3 world) const {
                const auto along = [&](Vec3 axis) {
                    const float squared = Dot(axis, axis);
                    return squared > 0 ? Dot(world, axis) / squared : 0;
                };
                return {along(x), along(y), along(z)};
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

        // Where a carried effect stood when its carrier stood at `carrier`.
        Stand StoodWith(const Placement& placement, const Stand& carrier) {
            const Stand& carrierNow = placement.carriedBy->now;
            const Basis now = Along(carrierNow.at, carrierNow.forward, carrierNow.up), then = Along(carrier.at, carrier.forward, carrier.up);
            const auto turned = [&](Vec3 v) { return then.ToWorld(now.ToLocal(v)); };
            return {carrier.at + turned(placement.at - carrierNow.at), turned(placement.forward), turned(placement.up)};
        }

        Basis BasisAt(const Placement& placement, float time) {
            if (placement.carriedBy) {
                const Stretch on = StretchAt(*placement.carriedBy, placement.age - (std::max)(time, -placement.flightFrom));
                const Stand from = StoodWith(placement, *on.from), to = StoodWith(placement, *on.to);
                const auto between = [&on](Vec3 a, Vec3 b) { return a + (b - a) * on.share; };
                Basis basis = Along(between(from.at, to.at), between(from.forward, to.forward), between(from.up, to.up));
                if (on.lasts > 0) basis.velocity = (to.at - from.at) * (1 / on.lasts);
                return basis;
            }
            if (!placement.flight) {
                Basis basis = Along(placement.at, placement.forward, placement.up);
                basis.x = basis.x * placement.stretch.x;
                basis.y = basis.y * placement.stretch.y;
                basis.z = basis.z * placement.stretch.z;
                return basis;
            }
            const ShotFlight::Flight& flight = *placement.flight;
            time += placement.flightFrom;
            const float clamped = std::clamp(time, 0.0f, flight.ends);
            const auto state = ShotFlight::StateAt(flight, clamped);
            Vec3 velocity = Of(state.velocity);
            // Lying still or gone, it keeps facing the way it last flew.
            Vec3 facing = velocity;
            if (Length(facing) < 1) {
                for (auto leg = flight.legs.rbegin(); leg != flight.legs.rend() && Length(facing) < 1; ++leg)
                    facing = Of(leg->velocity);
            }
            Basis basis = Along(Of(state.at), Length(facing) < 1 ? placement.forward : facing);
            basis.velocity = time < flight.ends ? velocity : Vec3{};
            return basis;
        }

        // ---- Playing back ----

        struct Particle {
            float lived = 0; // The share of its life behind it.
            Vec3 at, velocity;
            Vec3 size;
            std::array<float, 4> color{1, 1, 1, 1}, dynamic{1, 1, 1, 1};
            float rotation = 0;
            std::uint16_t frame = 0, nextFrame = 0;
            float frameBlend = 0;
            Vec3 meshTurns;
        };

        bool Shows(const Emitter& emitter, Relation relation) {
            if (!emitter.channels) return true;
            const auto bit = relation == Relation::Owner ? Channel::Owner : relation == Relation::Friendly ? Channel::Friendly : Channel::Enemy;
            return (emitter.channels & static_cast<std::uint8_t>(bit)) != 0;
        }

        // A point of a sphere or cylinder primitive, in the emitter's axes, and the way out from its middle.
        Vec3 SpherePoint(const Emitter::Sphere& sphere, Random& random, float loopTime, Vec3& outward) {
            float d[3];
            for (int axis = 0; axis < 3; ++axis) {
                d[axis] = random.Next() * 2 - 1;
                if (!sphere.positive[axis] && d[axis] > 0) d[axis] = -d[axis];
                if (!sphere.negative[axis] && d[axis] < 0) d[axis] = -d[axis];
                if (!sphere.positive[axis] && !sphere.negative[axis]) d[axis] = 0;
            }
            outward = Normal({d[0], d[1], d[2]}, {0, 0, 1});
            const float radius = FloatAt(sphere.radius, loopTime, random.Next(), 0);
            const float reach = sphere.surfaceOnly ? radius : radius * std::cbrt(random.Next());
            return VectorAt(sphere.startLocation, loopTime, random.Next(), {}) + outward * reach;
        }

        Vec3 CylinderPoint(const Emitter::Cylinder& cylinder, Random& random, float loopTime, Vec3& outward) {
            const float angle = random.Next() * Tau, radius = FloatAt(cylinder.radius, loopTime, random.Next(), 0) * (cylinder.surfaceOnly ? 1 : std::sqrt(random.Next()));
            const float height = FloatAt(cylinder.height, loopTime, random.Next(), 0) * (random.Next() - 0.5f);
            const float c = std::cos(angle) * radius, s = std::sin(angle) * radius;
            Vec3 point = cylinder.axis == 0 ? Vec3{height, c, s} : cylinder.axis == 1 ? Vec3{c, height, s} : Vec3{c, s, height};
            Vec3 across = point;
            (cylinder.axis == 0 ? across.x : cylinder.axis == 1 ? across.y : across.z) = 0;
            outward = Normal(across, {1, 0, 0});
            return VectorAt(cylinder.startLocation, loopTime, random.Next(), {}) + point;
        }

        // A life integral (Emitter::velocityLifeIntegral and the like) at a share of life; that share itself for none.
        Vec3 IntegralAt(const std::vector<std::array<float, 3>>& integral, float life) {
            if (integral.empty()) return {life, life, life};
            const float scaled = std::clamp(life, 0.0f, 1.0f) * LifeIntegralSteps;
            const int i = (std::min)(static_cast<int>(scaled), LifeIntegralSteps - 1);
            const float mix = scaled - static_cast<float>(i);
            const auto& a = integral[i];
            const auto& b = integral[i + 1];
            return {a[0] + (b[0] - a[0]) * mix, a[1] + (b[1] - a[1]) * mix, a[2] + (b[2] - a[2]) * mix};
        }

        // The seconds' worth of a rate that a multiplier over life has let through `age` seconds into a particle's life,
        // as the engine scales the rate each tick. An endless particle stays at the start of its life.
        Vec3 RateSeconds(const Curve& multiplier, const std::vector<std::array<float, 3>>& integral, bool endless, float age, float life) {
            if (!multiplier.Present()) return {age, age, age};
            if (endless) return VectorAt(multiplier, 0, 0.5f, {1, 1, 1}) * age;
            return IntegralAt(integral, age / life) * life;
        }

        // The seconds a particle lives, the first thing its random numbers decide.
        float LifeOf(const Emitter& emitter, const Placement& placement, Random& random, float loopTime) {
            if (LivesUntilStopped(emitter, placement)) return Never;
            if (emitter.endless) return EndlessLife;
            float life = 0;
            for (const Curve& lifetime : emitter.lifetimes)
                life += FloatAt(lifetime, loopTime, random.Next(), 0);
            return life;
        }

        // A particle born `loopTime` into its loop at `born` seconds into the effect, at the effect's `now`: where the
        // emitter was then, or at `origin` in the world for one made where another emitter's particle was. `startedAt`, when
        // given, is where in the world it was born, as it stands now for a local emitter.
        std::optional<Particle> Evaluate(const Emitter& emitter, const Placement& placement, std::uint32_t emitterIndex, std::uint32_t index, float born, float loopTime, float now, const Vec3* origin = nullptr, Vec3* startedAt = nullptr) {
            Random random(placement.seed, emitterIndex, index);
            const float age = now - born;
            const float life = LifeOf(emitter, placement, random, loopTime);
            const bool untilStopped = LivesUntilStopped(emitter, placement);
            if (age < 0 || life <= 0 || age >= life || (untilStopped && now >= placement.activeFor)) return std::nullopt;
            // The engine holds an endless particle at the start of its life.
            const float relative = emitter.endless ? 0 : age / life;
            const float scale = placement.scale;
            Particle particle;
            particle.lived = relative;
            const Basis spawned = BasisAt(placement, emitter.localSpace ? now : born);

            Vec3 offset{};
            for (const Curve& location : emitter.startLocations)
                offset = offset + VectorAt(location, loopTime, random.Next(), {});
            Vec3 outward{0, 0, 1};
            Vec3 velocity = VectorAt(emitter.startVelocity, loopTime, random.Next(), {});
            for (const auto& sphere : emitter.spheres) {
                Vec3 out;
                offset = offset + SpherePoint(sphere, random, loopTime, out);
                outward = out;
                if (sphere.velocity) velocity = velocity + out * FloatAt(sphere.velocityScale, loopTime, random.Next(), 1);
            }
            for (const auto& cylinder : emitter.cylinders) {
                Vec3 out;
                offset = offset + CylinderPoint(cylinder, random, loopTime, out);
                outward = out;
                if (cylinder.velocity) velocity = velocity + out * FloatAt(cylinder.velocityScale, loopTime, random.Next(), 1);
            }
            if (emitter.radialVelocity.Present()) velocity = velocity + Normal(offset, outward) * FloatAt(emitter.radialVelocity, loopTime, random.Next(), 0);
            if (origin && scale != 0) {
                // In the emitter's axes as it stood then, as the offsets above are.
                const Basis then = emitter.localSpace ? BasisAt(placement, born) : spawned;
                offset = offset + then.ToLocal(*origin - then.at) * (1 / scale);
            }

            // Worked out in the emitter's axes for a local emitter, in the world's for any other. A local emitter's modules that
            // work in the world still do: a velocity in the world (ParticleModuleVelocity's bInWorldSpace) turned into its
            // axes as they stood at the birth, as the engine's, and an acceleration in the world (bAlwaysInWorldSpace) added in
            // the world after them. The engine turns each frame's acceleration into that frame's axes, the same while the
            // socket keeps its turn.
            const auto toSpace = [&](Vec3 v, bool inWorld) { return emitter.localSpace ? v : inWorld ? v : spawned.ToWorld(v); };
            Vec3 worldShift;
            Vec3 worldVelocity;
            Vec3 start = emitter.localSpace ? offset * scale : spawned.at + spawned.ToWorld(offset) * scale;
            if (startedAt) *startedAt = emitter.localSpace ? spawned.at + spawned.ToWorld(start) : start;
            Vec3 moving = (emitter.localSpace && emitter.velocityInWorld ? BasisAt(placement, born).ToLocal(velocity) : toSpace(velocity, emitter.velocityInWorld)) * scale;
            if (emitter.inheritVelocity.Present() && !emitter.localSpace) moving = moving + Times(spawned.velocity, VectorAt(emitter.inheritVelocity, loopTime, random.Next(), {1, 1, 1}));
            Vec3 acceleration = VectorAt(emitter.acceleration, loopTime, random.Next(), {}) * scale;
            if (emitter.localSpace && emitter.accelerationInWorld) {
                worldShift = acceleration * (0.5f * age * age);
                worldVelocity = acceleration * age;
                acceleration = {};
            } else {
                acceleration = toSpace(acceleration, emitter.accelerationInWorld);
            }
            Vec3 travelled;
            Vec3 velocityNow = moving;
            if (emitter.velocityLife.Present() && emitter.velocityLifeAbsolute) {
                const Vec3 absolute = toSpace(VectorAt(emitter.velocityLife, relative, random.Next(), {}), false) * scale;
                travelled = absolute * age;
                velocityNow = absolute;
            } else if (emitter.endless) {
                travelled = moving * age;
            } else {
                travelled = Times(moving, IntegralAt(emitter.velocityLifeIntegral, relative) * life);
                if (emitter.velocityLife.Present()) velocityNow = Times(moving, VectorAt(emitter.velocityLife, relative, 0.5f, {1, 1, 1}));
            }
            Vec3 at = start + travelled + acceleration * (0.5f * age * age);
            velocityNow = velocityNow + acceleration * age;
            if (!emitter.accelerationLifeSpeed.empty()) {
                // A particle with no end to its life keeps the acceleration of its life's start.
                const bool held = emitter.endless || untilStopped;
                const Vec3 first = VectorAt(emitter.accelerationLife, 0, 0.5f, {});
                const Vec3 gained = held ? first * age : IntegralAt(emitter.accelerationLifeSpeed, relative) * life;
                const Vec3 reached = held ? first * (0.5f * age * age) : IntegralAt(emitter.accelerationLifeReach, relative) * (life * life);
                if (emitter.localSpace && emitter.accelerationLifeInWorld) {
                    worldShift = worldShift + reached * scale;
                    worldVelocity = worldVelocity + gained * scale;
                } else {
                    at = at + toSpace(reached, emitter.accelerationLifeInWorld) * scale;
                    velocityNow = velocityNow + toSpace(gained, emitter.accelerationLifeInWorld) * scale;
                }
            }
            if (emitter.directLocation.Present()) {
                // The engine's module puts the particle here every tick, whatever else moved it.
                constexpr float Step = 0.02f;
                const float pick = random.Next();
                const Vec3 here = VectorAt(emitter.directLocation, relative, pick, {});
                const Vec3 moving = emitter.endless ? Vec3{} : (VectorAt(emitter.directLocation, relative + Step, pick, {}) - here) * (1 / (Step * life));
                const Vec3 added = VectorAt(emitter.directOffset, loopTime, random.Next(), {});
                if (emitter.localSpace) {
                    at = (here + added) * scale;
                    velocityNow = moving * scale;
                    worldShift = {};
                    worldVelocity = {};
                } else {
                    const Basis carried = BasisAt(placement, now);
                    at = carried.at + (carried.ToWorld(here) + added) * scale;
                    velocityNow = carried.ToWorld(moving) * scale;
                }
            }
            if (emitter.orbitOffset.Present()) {
                const Vec3 orbit = VectorAt(emitter.orbitOffset, loopTime, random.Next(), {});
                const Vec3 turns = VectorAt(emitter.orbitRotation, loopTime, random.Next(), {}) + VectorAt(emitter.orbitRotationRate, loopTime, random.Next(), {}) * age;
                const Vec3 turned = Turn(orbit, turns) * scale;
                at = at + (emitter.localSpace ? turned : spawned.ToWorld(turned));
            }
            if (emitter.localSpace) {
                at = spawned.at + spawned.ToWorld(at) + worldShift;
                velocityNow = spawned.ToWorld(velocityNow) + worldVelocity;
            }
            particle.at = at;
            particle.velocity = velocityNow;

            Vec3 base = VectorAt(emitter.startSize, loopTime, random.Next(), {1, 1, 1}) * scale;
            // A mesh takes the stretch from the axes it stands in.
            if (emitter.kind != Kind::Mesh) base = Times(base, placement.stretch);
            Vec3 size = base;
            Vec3 color = VectorAt(emitter.startColor, loopTime, random.Next(), {1, 1, 1});
            float alpha = FloatAt(emitter.startAlpha, loopTime, random.Next(), 1);
            for (const Step& step : emitter.steps) {
                switch (step.what) {
                    case Step::What::SizeMultiplyLife: {
                        const Vec3 by = VectorAt(step.value, relative, random.Next(), {1, 1, 1});
                        if (step.axes[0]) size.x *= by.x;
                        if (step.axes[1]) size.y *= by.y;
                        if (step.axes[2]) size.z *= by.z;
                        break;
                    }
                    case Step::What::SizeScale: {
                        const Vec3 by = VectorAt(step.value, relative, random.Next(), {1, 1, 1});
                        size = {step.axes[0] ? base.x * by.x : size.x, step.axes[1] ? base.y * by.y : size.y, step.axes[2] ? base.z * by.z : size.z};
                        break;
                    }
                    case Step::What::SizeMultiplyVelocity: {
                        // The speed and the caps in the emitter's own units, as the engine's are; the size here is scaled.
                        const float unscaled = scale != 0 ? scale : 1;
                        const Vec3 by = VectorAt(step.value, relative, random.Next(), {1, 1, 1}) * (Length(velocityNow) / unscaled);
                        float* const axes[3] = {&size.x, &size.y, &size.z};
                        const float times[3] = {by.x, by.y, by.z};
                        for (std::size_t axis = 0; axis < 3; ++axis) {
                            if (!step.axes[axis]) continue;
                            float& value = *axes[axis];
                            value *= times[axis];
                            if (step.lowest[axis] > 0) value = (std::max)(value, step.lowest[axis] * unscaled);
                            if (step.highest[axis] > 0) value = (std::min)(value, step.highest[axis] * unscaled);
                        }
                        break;
                    }
                    case Step::What::ColorOverLife:
                        color = VectorAt(step.value, relative, random.Next(), color);
                        alpha = FloatAt(step.alpha, relative, random.Next(), alpha);
                        break;
                    case Step::What::ColorScaleOverLife:
                        color = Times(color, VectorAt(step.value, relative, random.Next(), {1, 1, 1}));
                        alpha *= FloatAt(step.alpha, relative, random.Next(), 1);
                        break;
                }
            }
            particle.size = size;
            const float fade = placement.fade;
            particle.color = {color.x * fade, color.y * fade, color.z * fade, alpha * fade};
            const float rate = FloatAt(emitter.rotationRate, loopTime, random.Next(), 0);
            particle.rotation = (FloatAt(emitter.startRotation, loopTime, random.Next(), 0) + rate * RateSeconds(emitter.rotationRateLife, emitter.rotationLifeIntegral, emitter.endless, age, life).x) * Tau;
            const int frames = emitter.framesX * emitter.framesY;
            if (frames > 1) {
                const float pick = random.Next();
                const bool film = emitter.movieRate.Present() && !emitter.randomFrame;
                float chosen = 0;
                if (film) {
                    const float first = emitter.movieStart < 0 ? std::floor(pick * frames) : static_cast<float>(emitter.movieStart);
                    chosen = std::fmod(first + age * (std::max)(FloatAt(emitter.movieRate, relative, random.Next(), 0), 0.0f), static_cast<float>(frames));
                } else {
                    chosen = std::clamp(emitter.randomFrame ? pick * frames : FloatAt(emitter.subImage, relative, pick, 0), 0.0f, static_cast<float>(frames - 1));
                }
                particle.frame = static_cast<std::uint16_t>(chosen);
                // A film runs on from its last image into its first.
                particle.nextFrame = static_cast<std::uint16_t>(film ? (static_cast<int>(chosen) + 1) % frames : (std::min)(static_cast<int>(chosen) + 1, frames - 1));
                particle.frameBlend = emitter.blendFrames ? chosen - std::floor(chosen) : 0;
                if (!emitter.blendFrames) particle.nextFrame = particle.frame;
            }
            particle.meshTurns = VectorAt(emitter.meshRotation, loopTime, random.Next(), {}) + Times(VectorAt(emitter.meshRotationRate, loopTime, random.Next(), {}), RateSeconds(emitter.meshRotationRateLife, emitter.meshRotationLifeIntegral, emitter.endless, age, life));
            if (emitter.dynamic) {
                for (std::size_t i = 0; i < emitter.dynamicParameters.size(); ++i) {
                    const DynamicParameter& parameter = emitter.dynamicParameters[i];
                    // Emitter time is the time into its loop; spawn-only values are those at birth.
                    const float when = parameter.emitterTime ? (parameter.spawnOnly ? loopTime : loopTime + age) : (parameter.spawnOnly ? 0 : relative);
                    const float value = FloatAt(parameter.value, when, random.Next(), 1);
                    using From = DynamicParameter::From;
                    const float velocity = parameter.from == From::VelocityX ? velocityNow.x : parameter.from == From::VelocityY ? velocityNow.y : parameter.from == From::VelocityZ ? velocityNow.z : Length(velocityNow);
                    particle.dynamic[i] = parameter.from == From::Value ? value : parameter.scaleVelocity ? velocity * value : velocity;
                }
            }
            return particle;
        }

        Position PositionOf(Vec3 v) {
            return {v.x, v.y, v.z};
        }

        // Where a particle that went straight from `from` to `to` first met the map, as a share of that way: the engine's
        // check runs `reach` units ahead of the particle, along where it moves.
        std::optional<float> ContactShare(const ShotFlight::Collision& world, Vec3 from, Vec3 to, float reach) {
            const Vec3 way = to - from;
            const float length = Length(way);
            if (length < 0.01f) return std::nullopt;
            const auto hit = world.Trace(PositionOf(from), PositionOf(to + way * (reach / length)));
            if (!hit) return std::nullopt;
            return std::clamp((hit->fraction * (length + reach) - reach) / length, 0.0f, 1.0f);
        }

        // A particle `age` seconds old, born at `startedAt`, that met the map on its way since its emitter's check began:
        // false where that kills it, else it stays where it met it.
        bool Collide(const Emitter::Collision& collision, const ShotFlight::Collision& world, Vec3 startedAt, float age, Particle& particle) {
            if (age <= collision.delay) return true;
            const Vec3 from = startedAt + (particle.at - startedAt) * (collision.delay / age);
            const auto share = ContactShare(world, from, particle.at, collision.reach * particle.size.x);
            if (!share) return true;
            if (collision.kills) return false;
            particle.at = from + (particle.at - from) * *share;
            particle.velocity = {};
            return true;
        }

        struct Contact {
            float at = 0; // Seconds into the effect.
            Vec3 where;
        };

        // When and where a particle first meets the map over its whole life, for what answers its collision event: on the
        // straight way from where its emitter's check begins to where its life ends, so the same at every moment it is asked.
        std::optional<Contact> ContactOf(const Emitter& emitter, const Placement& placement, std::uint32_t emitterIndex, std::uint32_t index, float born, float loopTime, const ShotFlight::Collision& world) {
            constexpr float JustBeforeEnd = 0.999f;
            Random random(placement.seed, emitterIndex, index);
            const float life = (emitter.endless ? EndlessLife : LifeOf(emitter, placement, random, loopTime)) * JustBeforeEnd;
            const float delay = emitter.collision.delay;
            if (life <= delay) return std::nullopt;
            Vec3 startedAt;
            const auto last = Evaluate(emitter, placement, emitterIndex, index, born, loopTime, born + life, nullptr, &startedAt);
            if (!last) return std::nullopt;
            const Vec3 from = startedAt + (last->at - startedAt) * (delay / life);
            const auto share = ContactShare(world, from, last->at, emitter.collision.reach * last->size.x);
            if (!share) return std::nullopt;
            return Contact{born + delay + (life - delay) * *share, from + (last->at - from) * *share};
        }

        // The map an emitter's particles meet, while its effect is known to be near enough the eye for the game to check them;
        // else null.
        const ShotFlight::Collision* CollidesWith(const Emitter& emitter, const Placement& placement, const ShotFlight::Collision* world) {
            const auto& collision = emitter.collision;
            return collision.on && placement.fromEye > 0 && (collision.within <= 0 || placement.fromEye <= collision.within) ? world : nullptr;
        }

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

            Loops(const Emitter& emitter, const Placement& placement, std::uint32_t emitterIndex, float systemDelay) {
                constexpr float Shortest = 0.01f;
                Random random(placement.seed, emitterIndex, 0x1b873593u);
                const auto between = [&random](float low, float high) { return low < high ? low + (high - low) * random.Next() : high; };
                if (emitter.loops > 0) count = emitter.loops;
                if (emitter.drawsEachLoop) drawn = (std::min)(MostDrawn, count);
                for (int i = 0; i < drawn; ++i) {
                    const float wait = between(emitter.delayLow, emitter.delay) + systemDelay;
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
        };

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

        // Every particle that may still be alive at `now`, oldest first, calling add(index, born, loopTime) for each, and for
        // those up to `reach` seconds older, which what was made of them may outlive. As the engine's, one is born each time
        // what the rate has summed to since the effect began, from loop to loop, reaches a whole number, and one each time the
        // way gone does so on a sum of its own (FParticleEmitterInstance::Spawn, UParticleModuleSpawnPerUnit::GetSpawnAmount).
        template<class Add>
        void Births(const Emitter& emitter, const Placement& placement, std::uint32_t emitterIndex, float systemDelay, float now, float reach, Add&& add) {
            const float stop = (std::min)(StopsAt(emitter, placement), now);
            if (stop < 0) return;
            const bool untilStopped = LivesUntilStopped(emitter, placement);
            const float oldest = untilStopped ? -Never : now - LongestLife(emitter) - reach;

            struct Birth {
                std::uint32_t index;
                float born;
                float loopTime;
            };

            Birth births[MostPerEmitter];
            int count = 0;
            const auto keep = [&](std::uint32_t index, float born, float loopBegins) {
                if (born < oldest || born > stop) return;
                // A ring: past the limit, the newest replace the oldest.
                births[count++ % MostPerEmitter] = {index, born, born - loopBegins};
            };

            const Loops loops(emitter, placement, emitterIndex, systemDelay);
            int first = loops.RoundAt(oldest);
            // Particles that live until the effect stops, in an endless loop, would have every loop walked from the start, as
            // a map's effects running since the match began. Only the newest fill the ring, so the walk starts near the end.
            constexpr int LoopsBack = 640;
            if (untilStopped && emitter.loops <= 0) first = (std::max)(0, loops.RoundAt(stop) - LoopsBack / loops.drawn * loops.drawn);

            const double rate = static_cast<double>(FloatAt(emitter.rate, 0, 0.5f, 0)) * FloatAt(emitter.rateScale, 0, 0.5f, 1);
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
                    Random random(placement.seed ^ 0x5bd1e995u, emitterIndex, static_cast<std::uint32_t>(loop * 64 + b));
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
                    const float born = running.begins + (emitter.made.empty() ? static_cast<float>(amount / rate) : BornAt(emitter, static_cast<float>(amount), step));
                    if (!emitter.ownRateOnlyStill || SpeedAt(placement, born) <= emitter.movingSpeed) keep(static_cast<std::uint32_t>(number) & 0x3fffffffu, born, running.begins);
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
                    const bool jumps = emitter.jumpSpeed > 0 && speed > emitter.jumpSpeed;
                    const double perSecond = speed < emitter.leastSpeed || jumps ? 0 : static_cast<double>(speed) * emitter.perUnit;
                    for (; loop < loops.count && perSecond > 0; ++loop) {
                        const Loops::Loop running = loops.At(loop);
                        const float starts = (std::max)(from, running.begins), ends = (std::min)({until, stop, running.begins + (std::min)(running.lasts, emitter.perUnitUntil)});
                        if (ends > starts) {
                            const double before = byWay.made;
                            byWay.Add(before + (std::clamp(oldest, starts, ends) - starts) * perSecond, before + (ends - starts) * perSecond, [&](long long number) {
                                const float born = starts + static_cast<float>((static_cast<double>(number) - before) / perSecond);
                                keep(0x40000000u | (counted & 0x3fffu) << 16 | (static_cast<std::uint32_t>(number) & 0xffffu), born, running.begins);
                            });
                        }
                        if (running.begins + running.lasts > until) break;
                    }
                });
            }
            const std::span kept(births, static_cast<std::size_t>((std::min)(count, MostPerEmitter)));
            const auto older = [](const Birth& a, const Birth& b) { return a.born != b.born ? a.born < b.born : a.index < b.index; };
            if (!std::is_sorted(kept.begin(), kept.end(), older)) std::sort(kept.begin(), kept.end(), older);
            for (const Birth& birth : kept)
                add(birth.index, birth.born, birth.loopTime);
        }

        // The game keeps a running beam emitter lit (FParticleBeam2EmitterInstance::Tick and Spawn): each of its beams is
        // replaced as it dies, or, where it has a rate, at least one is alive and the rate's come on top while there is room.
        // Calls add(index, born, loopTime) for each beam born by `now` that lives beyond `since`.
        template<class Add>
        void BeamBirths(const Emitter& emitter, const Placement& placement, std::uint32_t emitterIndex, float systemDelay, float now, float since, Add&& add) {
            constexpr float ShortestLife = 0.01f;
            constexpr float LivesInStretch = 16;
            const float stop = (std::min)(StopsAt(emitter, placement), now);
            // The engine takes a beam's rate without its scale.
            const float rate = FloatAt(emitter.rate, 0, 0.5f, 0);
            const int lit = rate > 0 && !emitter.alwaysOn ? 1 : emitter.beamCount;
            // Walked from the start of the stretch of time before the running one, so that the beams alive now are the same
            // whatever moment the clock came from.
            const float stretchLasts = LivesInStretch * (std::max)(LongestLife(emitter), ShortestLife);
            const int stretch = LivesUntilStopped(emitter, placement) ? 0 : (std::max)(0, static_cast<int>(stop / stretchLasts) - 1);
            const Loops loops(emitter, placement, emitterIndex, systemDelay);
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
                        Random random(placement.seed, emitterIndex, index);
                        const float born = (std::min)(static_cast<float>(at), stop);
                        const float life = LifeOf(emitter, placement, random, born - begins);
                        dies[static_cast<std::size_t>(alive++)] = at + (std::max)(life, ShortestLife);
                        if (at + life > since + Rounding) add(index, born, born - begins);
                    }
                    double until = (std::min)(ends, *std::min_element(dies.begin(), dies.begin() + alive));
                    if (rate > 0) until = (std::min)(until, at + (next - sum) / rate);
                    sum += (until - at) * rate;
                    at = until;
                }
            }
        }

        // A vector with each of its axes drawn on its own, as the engine draws one from a range (FRawDistribution::GetValue3Random).
        Vec3 DrawnAt(const Curve& curve, float time, Random& random) {
            return {VectorAt(curve, time, random.Next(), {}).x, VectorAt(curve, time, random.Next(), {}).y, VectorAt(curve, time, random.Next(), {}).z};
        }

        // Where the game's end for the beams was `time` seconds into the effect.
        Vec3 TargetAt(const Placement& placement, float time) {
            if (!placement.targetBy) return placement.target;
            const Stretch on = StretchAt(*placement.targetBy, placement.age - time);
            return placement.target + on.from->at + (on.to->at - on.from->at) * on.share - placement.targetBy->now.at;
        }

        // The game hasn't said yet where the beams of this emitter end, or those of the one it sits at the end of.
        bool EndsNowhere(const Emitter& emitter, const Placement& placement) {
            return emitter.reaches == Emitter::Reaches::Given && placement.target == Vec3{};
        }

        Random BeamRandom(const Placement& placement, std::uint32_t emitterIndex, std::uint32_t index) {
            return Random(placement.seed ^ 0x68e31da4u, emitterIndex, index);
        }

        struct BeamEnds {
            Vec3 source;
            Vec3 target;
        };

        // Where a beam born at `born` runs from and to at `now`.
        BeamEnds BeamEndsAt(const Emitter& emitter, const Placement& placement, float born, float now, Random& own) {
            using Reaches = Emitter::Reaches;
            const auto placeOf = [&](const Emitter::BeamEnd& end) {
                const Basis axes = BasisAt(placement, end.stays ? born : now);
                return axes.at + axes.ToWorld(DrawnAt(end.at, 0, own)) * placement.scale;
            };

            const Vec3 source = placeOf(emitter.beamSource) + DrawnAt(emitter.beamSource.added, 0, own);
            Vec3 target;
            if (emitter.reaches == Reaches::Given)
                target = TargetAt(placement, emitter.beamTarget.stays ? born : now);
            else if (emitter.reaches == Reaches::Own)
                target = placeOf(emitter.beamTarget);
            else
                target = source + Normal(BasisAt(placement, now).x, {1, 0, 0}) * emitter.beamAhead;
            return {source, target + DrawnAt(emitter.beamTarget.added, 0, own)};
        }

        // The particles an emitter makes where another's are born or die, as the engine's event modules do: for each such
        // particle of an emitter that raises the event, calling add(index, born, loopTime, where it was).
        template<class Add>
        void Answer(const System& system, const Emitter& emitter, const Emitter::Answered& answered, const Placement& placement, float systemDelay, Relation relation, float now, const ShotFlight::Collision* world, Add&& add) {
            constexpr int MostEach = 32;
            constexpr float JustBefore = 0.001f;
            using Moment = Emitter::Moment;
            for (std::size_t s = 0; s < system.emitters.size(); ++s) {
                const Emitter& source = system.emitters[s];
                const bool raises = std::any_of(source.raises.begin(), source.raises.end(), [&answered](const Emitter::Raised& each) { return each.event == answered.event && each.moment == answered.moment; });
                const ShotFlight::Collision* sourceMeets = CollidesWith(source, placement, world);
                if (!raises || &source == &emitter || !Shows(source, relation) || EndsNowhere(source, placement) || (answered.moment == Moment::Death && source.endless) || (answered.moment == Moment::Contact && !sourceMeets)) continue;
                const auto sourceIndex = static_cast<std::uint32_t>(s);
                const auto answer = [&](std::uint32_t index, float born, float loopTime) {
                    float at = born;
                    Vec3 where;
                    if (answered.moment == Moment::Contact) {
                        const auto contact = ContactOf(source, placement, sourceIndex, index, born, loopTime, *sourceMeets);
                        if (!contact || contact->at > now) return;
                        at = contact->at;
                        where = contact->where;
                    } else {
                        if (answered.moment == Moment::Death) {
                            Random random(placement.seed, sourceIndex, index);
                            at += LifeOf(source, placement, random, loopTime);
                        }
                        if (at > now) return;
                        if (source.kind == Kind::Beam) {
                            // The engine keeps a beam's particle at its target (UParticleModuleTypeDataBeam2::Update).
                            Random own = BeamRandom(placement, sourceIndex, index);
                            where = BeamEndsAt(source, placement, born, at, own).target;
                        } else {
                            const auto from = Evaluate(source, placement, sourceIndex, index, born, loopTime, answered.moment == Moment::Death ? (std::max)(born, at - JustBefore) : at);
                            if (!from) return;
                            where = from->at;
                        }
                    }
                    Random counted(placement.seed ^ 0x3c6ef372u, sourceIndex, index);
                    const int count = std::clamp(static_cast<int>(std::lround(FloatAt(answered.count, loopTime, counted.Next(), 1))), 0, MostEach);
                    for (int each = 0; each < count; ++each)
                        add(index * 2654435761u + static_cast<std::uint32_t>(each) + sourceIndex, at, loopTime, where);
                };

                if (source.kind == Kind::Beam)
                    BeamBirths(source, placement, sourceIndex, systemDelay, now, now - LongestLife(emitter), answer);
                else
                    Births(source, placement, sourceIndex, systemDelay, now, LongestLife(emitter), answer);
            }
        }

        // The points of a beam from `source` along `way`, as the engine draws one (FDynamicBeam2EmitterData's FillVertexData_NoNoise
        // and FillData_Noise): the image runs from its source to its target.
        void AddBeam(const Emitter& emitter, const Basis& axes, float scale, Vec3 source, Vec3 way, float age, const Particle& particle, Random own, Frame& frame) {
            const auto& noise = emitter.noise;
            const float length = Length(way);
            const int drawn = noise.fewest + static_cast<int>(own.Next() * static_cast<float>(noise.points - noise.fewest));
            const int pushed = noise.each > 0 ? (std::min)(drawn, static_cast<int>(length / noise.each)) : drawn;
            const float shortened = noise.each > 0 ? FloatAt(noise.shortScale, static_cast<float>(pushed) / static_cast<float>(drawn), 0.5f, 1) : 1;
            const float push = scale * shortened * FloatAt(noise.rangeScale, particle.lived, 0.5f, 1);
            const auto jump = static_cast<std::uint32_t>(noise.lasts > 0 ? age / noise.lasts : 0);
            const auto pushAt = [&](int point) {
                Random jumped(own.state, jump, static_cast<std::uint32_t>(point));
                return axes.ToWorld(DrawnAt(noise.range, static_cast<float>(point) / static_cast<float>(drawn + 1), jumped)) * push;
            };

            const int pieces = noise.points > 0 ? pushed + 1 : (std::max)(emitter.beamPieces, 1);
            const float grown = emitter.beamSpeed > 0 ? (std::min)(age * emitter.beamSpeed / length, 1.0f) : 1;
            float along = 0;
            for (int i = 0; i <= pieces && (i == 0 || along < grown); ++i) {
                along = (std::min)(static_cast<float>(i) / static_cast<float>(pieces), grown);
                // A curve whose ends both lead straight on is a line with its points gathered at the ends.
                Vec3 at = source + way * (emitter.beamPieces > 0 ? along * along * (3 - 2 * along) : along);
                if (i > 0 && i <= pushed) at = at + pushAt(i - 1);
                const float u = noise.points > 0 ? static_cast<float>(i) / static_cast<float>(noise.points) : emitter.tileDistance > 0 ? along * length / emitter.tileDistance : along;
                // Its size is what it reaches to either side.
                const float width = 2 * particle.size.x * (emitter.tapers ? FloatAt(emitter.taper, along, 0.5f, 1) * FloatAt(emitter.taperScale, along, 0.5f, 1) : 1);
                frame.points.push_back({at, width, u, particle.color, particle.dynamic});
            }
        }

        void AddBeams(const Emitter& emitter, std::uint32_t emitterIndex, const Placement& placement, float systemDelay, float now, Batch batch, Frame& frame) {
            const Basis here = BasisAt(placement, now);
            BeamBirths(emitter, placement, emitterIndex, systemDelay, now, now, [&](std::uint32_t index, float born, float loopTime) {
                const auto particle = Evaluate(emitter, placement, emitterIndex, index, born, loopTime, now);
                if (!particle) return;
                Random own = BeamRandom(placement, emitterIndex, index);
                const auto [source, target] = BeamEndsAt(emitter, placement, born, now, own);
                const Vec3 way = target - source;
                if (Length(way) < 1) return;
                batch.first = static_cast<std::uint32_t>(frame.points.size());
                AddBeam(emitter, here, placement.scale, source, way, now - born, *particle, own, frame);
                batch.count = static_cast<std::uint32_t>(frame.points.size()) - batch.first;
                batch.origin = source + way * 0.5f;
                frame.batches.push_back(batch);
            });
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

    void Curve::At(float time, float random, float* out) const {
        const std::size_t chunk = static_cast<std::size_t>(width) * (op == 1 ? 1 : 2);
        const std::size_t entries = values.size() / chunk;
        if (!entries) {
            for (int c = 0; c < width; ++c)
                out[c] = 0;
            return;
        }

        float t = (std::max)(0.0f, (time - start) * scale);
        std::size_t i = static_cast<std::size_t>(t);
        float mix = t - static_cast<float>(i);
        if (i >= entries - 1) {
            i = entries - 1;
            mix = 0;
        }

        const float* a = &values[i * chunk];
        const float* b = &values[(std::min)(i + 1, entries - 1) * chunk];
        for (int c = 0; c < width; ++c) {
            const float low = a[c] + (b[c] - a[c]) * mix;
            if (op == 1) {
                out[c] = low;
                continue;
            }
            const float high = a[width + c] + (b[width + c] - a[width + c]) * mix;
            out[c] = op == 2 ? low + (high - low) * random : random > 0.5f ? high : low;
        }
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
            if (emitter.unseen || (stops && age >= activeFor && (emitter.killOnDeactivate || emitter.trailDiesWithSource))) continue;
            if (emitter.endless && stops && age < activeFor) return false;
            // An effect that stops spawns until then, as Simulate does: Bewitching Evie's AlwaysOn bubbles all match long.
            const float spawning = stops ? (std::min)(LastSpawn(system, emitter, system.delay), activeFor + ahead) : OneOffSpawning(system, emitter, system.delay);
            if (now < spawning + LongestLife(emitter)) return false;
        }
        return true;
    }

    bool ReachesTarget(const System& system) {
        return std::any_of(system.emitters.begin(), system.emitters.end(), [](const Emitter& emitter) { return emitter.kind == Kind::Beam && emitter.reaches == Emitter::Reaches::Given; });
    }

    float WayNeeded(const System& system) {
        constexpr float Longest = 6;
        float needed = 0, answering = 0;
        for (const Emitter& emitter : system.emitters) {
            const float life = LongestLife(emitter);
            // What answers another's particles asks for those as old as its own may still be.
            if (!emitter.answers.empty()) answering = (std::max)(answering, life);
            const bool stays = emitter.kind == Kind::Beam ? emitter.beamSource.stays || emitter.beamTarget.stays : !emitter.localSpace;
            if (emitter.perUnit > 0 || emitter.ownRateOnlyStill || stays) needed = (std::max)(needed, life);
        }
        return needed > 0 ? (std::min)(needed + answering, Longest) : 0;
    }

    float SeenAt(const Emitter& emitter, float distance) {
        float seen = 1;
        if (emitter.nearCulled) seen *= emitter.nearFade > emitter.nearCull ? std::clamp((distance - emitter.nearCull) / (emitter.nearFade - emitter.nearCull), 0.0f, 1.0f) : distance < emitter.nearCull ? 0.0f : 1.0f;
        if (emitter.farCulled) seen *= emitter.farCull > emitter.farFade ? std::clamp((emitter.farCull - distance) / (emitter.farCull - emitter.farFade), 0.0f, 1.0f) : distance > emitter.farCull ? 0.0f : 1.0f;
        return seen;
    }

    namespace {
        // Through a narrower lens, what is across the view from the eye lies further out by the lens at the same depth, and
        // grows with it: a sprite turned along an axis by as much as the axis does.
        void ThroughLens(const Placement& placement, Frame& frame, std::size_t firstBatch) {
            const Vec3 eye = placement.lensEye, ahead = placement.lensAhead;
            const float lens = placement.lens;
            const auto across = [&](Vec3 v) {
                const Vec3 along = ahead * Dot(v, ahead);
                return along + (v - along) * lens;
            };
            const auto widen = [&](Vec3 at) { return eye + across(at - eye); };
            for (std::size_t each = firstBatch; each < frame.batches.size(); ++each) {
                Batch& batch = frame.batches[each];
                batch.origin = widen(batch.origin);
                const Kind kind = batch.system->emitters[static_cast<std::size_t>(batch.emitter)].kind;
                for (std::uint32_t i = batch.first; i < batch.first + batch.count; ++i) {
                    if (kind == Kind::Mesh) {
                        auto& transform = frame.meshes[i].transform;
                        for (int column = 0; column < 3; ++column) {
                            const Vec3 turned = across({transform[0][column], transform[1][column], transform[2][column]});
                            transform[0][column] = turned.x;
                            transform[1][column] = turned.y;
                            transform[2][column] = turned.z;
                        }
                        const Vec3 at = widen({transform[0][3], transform[1][3], transform[2][3]});
                        transform[0][3] = at.x;
                        transform[1][3] = at.y;
                        transform[2][3] = at.z;
                    } else if (kind == Kind::Ribbon || kind == Kind::Beam) {
                        frame.points[i].at = widen(frame.points[i].at);
                        frame.points[i].width *= lens;
                    } else {
                        Sprite& sprite = frame.sprites[i];
                        sprite.at = widen(sprite.at);
                        sprite.width *= lens;
                        const float length = Length(sprite.axis);
                        if ((sprite.facing == Facing::Velocity || sprite.facing == Facing::LockedRoll) && length > 0) {
                            sprite.axis = across(sprite.axis * (1 / length));
                            sprite.height *= Length(sprite.axis);
                        } else {
                            sprite.height *= lens;
                        }
                    }
                }
            }
        }
    } // namespace

    void Simulate(const System& system, const Placement& given, Frame& frame) {
        const std::size_t firstBatch = frame.batches.size();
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
        const bool ownerHasOwn = std::any_of(system.emitters.begin(), system.emitters.end(), [](const Emitter& emitter) { return emitter.channels & static_cast<std::uint8_t>(Channel::Owner); });
        const Relation relation = placement.relation == Relation::Owner && !ownerHasOwn ? Relation::Friendly : placement.relation;
        const auto world = system.collides ? ShotFlight::WorldCollision() : nullptr;
        for (std::size_t e = 0; e < system.emitters.size(); ++e) {
            const Emitter& emitter = system.emitters[e];
            if (emitter.unseen || !Shows(emitter, relation) || EndsNowhere(emitter, placement)) continue;
            if (emitter.farCulled && placement.fromEye > emitter.farCull) continue;
            if ((emitter.killOnDeactivate || emitter.trailDiesWithSource) && now >= placement.activeFor) continue;
            const auto emitterIndex = static_cast<std::uint32_t>(e);
            const Basis here = BasisAt(placement, now);
            Batch batch{&system, static_cast<int>(e), here.at};
            batch.age = now;
            if (emitter.kind == Kind::Beam) {
                AddBeams(emitter, emitterIndex, placement, systemDelay, now, batch, frame);
                continue;
            }
            batch.first = static_cast<std::uint32_t>(emitter.kind == Kind::Mesh ? frame.meshes.size() : emitter.kind == Kind::Ribbon ? frame.points.size() : frame.sprites.size());
            Particle newest;
            bool any = false;
            const ShotFlight::Collision* meets = CollidesWith(emitter, placement, world.get());
            const auto add = [&](std::uint32_t index, float born, float loopTime, const Vec3* origin) {
                Vec3 beamsEnd;
                if (emitter.onBeamsEnd) {
                    Random own = BeamRandom(placement, emitterIndex, index);
                    beamsEnd = BeamEndsAt(emitter, placement, born, born, own).target;
                    origin = &beamsEnd;
                }

                Vec3 startedAt;
                auto particle = Evaluate(emitter, placement, emitterIndex, index, born, loopTime, now, origin, meets ? &startedAt : nullptr);
                if (!particle || (meets && !Collide(emitter.collision, *meets, startedAt, now - born, *particle))) return;
                any = true;
                newest = *particle;
                const auto& color = particle->color;
                switch (emitter.kind) {
                    case Kind::Ribbon:
                        frame.points.push_back({particle->at, particle->size.x, 0, color, particle->dynamic});
                        break;
                    case Kind::Mesh: {
                        MeshParticle mesh;
                        const Basis axes = emitter.meshFacesVelocity && Length(particle->velocity) > 1 ? Along(particle->at, particle->velocity) : BasisAt(placement, emitter.localSpace ? now : born);
                        const Vec3 columns[3] = {axes.ToWorld(Turn({1, 0, 0}, particle->meshTurns)), axes.ToWorld(Turn({0, 1, 0}, particle->meshTurns)), axes.ToWorld(Turn({0, 0, 1}, particle->meshTurns))};
                        const float sizes[3] = {particle->size.x, particle->size.y, particle->size.z};
                        const float place[3] = {particle->at.x, particle->at.y, particle->at.z};
                        for (int row = 0; row < 3; ++row) {
                            for (int column = 0; column < 3; ++column)
                                mesh.transform[row][column] = (row == 0 ? columns[column].x : row == 1 ? columns[column].y : columns[column].z) * sizes[column];
                            mesh.transform[row][3] = place[row];
                        }
                        mesh.color = color;
                        mesh.dynamic = particle->dynamic;
                        mesh.towardEye = FloatAt(emitter.cameraOffset, 0, 0.5f, 0);
                        frame.meshes.push_back(mesh);
                        break;
                    }
                    default: {
                        Sprite sprite;
                        sprite.at = particle->at;
                        sprite.width = particle->size.x;
                        sprite.height = emitter.rectangle ? particle->size.y : particle->size.x;
                        sprite.rotation = particle->rotation;
                        sprite.towardEye = FloatAt(emitter.cameraOffset, 0, 0.5f, 0);
                        sprite.color = color;
                        sprite.frame = particle->frame;
                        sprite.nextFrame = particle->nextFrame;
                        sprite.frameBlend = particle->frameBlend;
                        sprite.dynamic = particle->dynamic;
                        sprite.facing = emitter.facing;
                        if (emitter.facing == Facing::Velocity) {
                            sprite.axis = particle->velocity;
                        } else if (emitter.facing == Facing::LockedFacing || emitter.facing == Facing::LockedRoll) {
                            const Vec3 axes[3] = {here.x, here.y, here.z};
                            sprite.axis = Normal(axes[emitter.lockAxis], {0, 0, 1}) * emitter.lockSign;
                        }
                        frame.sprites.push_back(sprite);
                        break;
                    }
                }
            };

            Births(emitter, placement, emitterIndex, systemDelay, now, 0, [&add](std::uint32_t index, float born, float loopTime) { add(index, born, loopTime, nullptr); });
            for (const Emitter::Answered& answered : emitter.answers)
                Answer(system, emitter, answered, placement, systemDelay, relation, now, world.get(), [&add](std::uint32_t index, float born, float loopTime, const Vec3& where) { add(index, born, loopTime, &where); });
            if (emitter.kind == Kind::Ribbon) {
                // The newest point stays with the emitter, as the game's trail is tied to its source.
                if (any && now < placement.activeFor) frame.points.push_back({here.at, newest.size.x, 0, newest.color, newest.dynamic});
                if (emitter.trailLimit > 1 && frame.points.size() - batch.first > static_cast<std::size_t>(emitter.trailLimit)) frame.points.erase(frame.points.begin() + batch.first, frame.points.end() - emitter.trailLimit);
                const auto count = static_cast<std::uint32_t>(frame.points.size()) - batch.first;
                if (count < 2) {
                    frame.points.resize(batch.first);
                    continue;
                }
                float along = 0;
                for (std::uint32_t i = count - 1; i-- > 0;) {
                    auto& point = frame.points[batch.first + i];
                    along += Length(frame.points[batch.first + i + 1].at - point.at);
                    point.u = emitter.tileDistance > 0 ? along / emitter.tileDistance : 0;
                }
                if (emitter.tileDistance <= 0 && along > 0) {
                    float walked = 0;
                    for (std::uint32_t i = count - 1; i-- > 0;) {
                        walked += Length(frame.points[batch.first + i + 1].at - frame.points[batch.first + i].at);
                        frame.points[batch.first + i].u = walked / along;
                    }
                }
                batch.count = count;
            } else {
                batch.count = static_cast<std::uint32_t>(emitter.kind == Kind::Mesh ? frame.meshes.size() : frame.sprites.size()) - batch.first;
            }
            if (batch.count) frame.batches.push_back(batch);
        }
        if (given.lens != 1) ThroughLens(given, frame, firstBatch);
    }
} // namespace MatchLedger::Effects
