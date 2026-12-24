#include "FightView/MatchLedgerMapLight.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include "Assets/MatchLedgerMaterialUtil.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Product/MatchLedgerRuntime.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Support/MatchLedgerText.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::MapLight {
    namespace {
        namespace fs = std::filesystem;
        using Json = nlohmann::json;
        using Bytes = std::vector<std::uint8_t>;
        using Color = std::array<float, 3>;
        // Nine harmonics for each of red, green and blue.
        using Harmonics = std::array<std::array<float, 9>, 3>;

        constexpr std::uint32_t PackageVersion = MaterialUtil::PackageVersion;
        constexpr float Pi = 3.14159265f;
        constexpr float CellSize = 256;
        // A sample reaching further than this many cells is far-reaching: what is left where the ordinary ones end.
        constexpr float WidestCells = 2;
        constexpr std::size_t MostSamples = 4u << 20, SampleBytes = 33;
        // As far as a map's own buildings and cliffs stand, and short of its sky dome and far backdrop, which are
        // drawn solid but stop no light in the game: those start at about 12,500 units on the maps that have them.
        constexpr double SunDistance = 10000;
        // With less of a map than this in the sun, something that isn't a shadow caster is taken to be in the way,
        // and the sun shines everywhere, as it does before the trace.
        constexpr float LeastSunlitShare = 0.05f;
        // A lamp weaker than this at a sample, in its brightest colour, isn't looked for from there.
        constexpr float FaintestLamp = 0.004f;
        // A lamp sits in a fitting the game leaves out of its trace and the map's surfaces include, so the look
        // towards it stops this far short.
        constexpr float LampFitting = 48;
        // The light environment's MaxModulatedShadowColor, and the sine of its MinShadowAngle of 25 degrees.
        constexpr float MostLeftInShadow = 0.5f, LowestShadowLight = 0.42261826f;
        // How far inside the reach of its ordinary samples a place is, added up over them, from which the engine's
        // answer stands as it is: one sample from 0.7 of its reach, or several farther out.
        constexpr float FullyCovered = 0.5f;
        // A character's light is its middle's and that of two places below it, down to its feet.
        constexpr int UprightPlaces = 3;
        constexpr float UprightStep = 45;
        // The constant band, the upright one of the engine's sky functions, and an even ambient's constant band.
        const float Band0 = 0.5f / std::sqrt(Pi), SkyBand0 = 1 / std::sqrt(Pi), SkyBand1 = 0.5f * std::sqrt(3 / Pi);

        std::array<float, 9> Basis(const std::array<float, 3>& d) {
            const float x = d[0], y = d[1], z = d[2];
            return {0.282095f, -0.488603f * y, 0.488603f * z, -0.488603f * x, 1.092548f * x * y, -1.092548f * y * z, 0.315392f * (3 * z * z - 1), -1.092548f * x * z, 0.546274f * (x * x - y * y)};
        }

        float Brightness(const Color& color) {
            return 0.3f * color[0] + 0.59f * color[1] + 0.11f * color[2];
        }

        void AddFrom(Harmonics& light, const std::array<float, 3>& from, const Color& color, float weight) {
            const auto basis = Basis(from);
            for (std::size_t channel = 0; channel < 3; ++channel)
                for (std::size_t band = 0; band < 9; ++band)
                    light[channel][band] += basis[band] * color[channel] * weight;
        }

        // The engine's upper and lower sky functions: a hemisphere's worth each, which add up to an even ambient.
        void AddSky(Harmonics& light, const Color& upper, const Color& lower, float weight) {
            for (std::size_t channel = 0; channel < 3; ++channel) {
                light[channel][0] += (upper[channel] + lower[channel]) * SkyBand0 * weight;
                light[channel][2] += (upper[channel] - lower[channel]) * SkyBand1 * weight;
            }
        }

        // The share of a lamp's light that arrives at a place, as the engine's point and spot lights fall off, with
        // the way to the lamp and how far it is. Nothing past its reach or outside its cone.
        struct Arriving {
            float share = 0, distance = 0;
            std::array<float, 3> from{};
        };

        Arriving ArrivingFrom(const Field::Lamp& lamp, const std::array<float, 3>& where) {
            const std::array<float, 3> away{lamp.where[0] - where[0], lamp.where[1] - where[1], lamp.where[2] - where[2]};
            const float distanceSquared = away[0] * away[0] + away[1] * away[1] + away[2] * away[2];
            const float inside = 1 - distanceSquared / (lamp.radius * lamp.radius);
            if (inside <= 0 || distanceSquared < 1e-4f) return {};
            Arriving arriving;
            arriving.distance = std::sqrt(distanceSquared);
            arriving.from = {away[0] / arriving.distance, away[1] / arriving.distance, away[2] / arriving.distance};
            if (lamp.outerCosine >= -1) {
                const float along = -(arriving.from[0] * lamp.along[0] + arriving.from[1] * lamp.along[1] + arriving.from[2] * lamp.along[2]);
                const float cone = std::clamp((along - lamp.outerCosine) / (lamp.innerCosine - lamp.outerCosine), 0.0f, 1.0f);
                if (cone <= 0) return {};
                arriving.share = cone * cone;
            } else {
                arriving.share = 1;
            }
            arriving.share *= std::pow(inside, lamp.falloff);
            return arriving;
        }

        std::uint64_t CellKey(std::int64_t x, std::int64_t y, std::int64_t z) {
            constexpr std::int64_t Offset = 1 << 20, Mask = (1 << 21) - 1;
            return (static_cast<std::uint64_t>((x + Offset) & Mask) << 42) | (static_cast<std::uint64_t>((y + Offset) & Mask) << 21) | static_cast<std::uint64_t>((z + Offset) & Mask);
        }

        std::int64_t CellOf(float value, float cellSize) {
            return static_cast<std::int64_t>(std::floor(value / cellSize));
        }

        // How much of a sun reaches a place, looked for from its upper body and its legs, which share a step into the shade.
        float SeenFrom(const ShotFlight::Collision& world, const std::array<float, 3>& where, const std::array<float, 3>& toSun) {
            constexpr float Heights[] = {30, -40};
            float seen = 0;
            for (const float height : Heights) {
                const Position from{where[0], where[1], where[2] + height};
                const Position to{from.x + toSun[0] * SunDistance, from.y + toSun[1] * SunDistance, from.z + toSun[2] * SunDistance};
                if (!world.Trace(from, to)) seen += 1.0f / static_cast<float>(std::size(Heights));
            }
            return seen;
        }

        Light Packed(const std::array<float, 3>& toLight, const Color& color, const Harmonics& rest, float scale) {
            Light light;
            light.toLight = toLight;
            light.color = color;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                light.harmonics[0][channel] = rest[channel][0] * scale;
                for (std::size_t band = 0; band < 4; ++band) {
                    light.harmonics[1 + channel * 2][band] = rest[channel][1 + band] * scale;
                    light.harmonics[2 + channel * 2][band] = rest[channel][5 + band] * scale;
                }
            }
            return light;
        }
    } // namespace

    SkyLight SkyLightOf(const Light& light) {
        // The engine's sky functions are (1/sqrt(pi), 0, +-0.4886) in the constant and upright bands; each colour is
        // the light's projection on one, divided by its squared length, and comes out of the light before the next.
        constexpr float Constant = 0.5641896f, Upright = 0.4886025f, LengthSquared = Constant * Constant + Upright * Upright;
        SkyLight sky;
        for (std::size_t channel = 0; channel < 3; ++channel) {
            float constant = light.harmonics[0][channel], upright = light.harmonics[1 + channel * 2][1];
            sky.upper[channel] = std::max(0.0f, (constant * Constant + upright * Upright) / LengthSquared);
            constant -= Constant * sky.upper[channel];
            upright -= Upright * sky.upper[channel];
            sky.lower[channel] = std::max(0.0f, (constant * Constant - upright * Upright) / LengthSquared);
        }
        return sky;
    }

    Light Plain() {
        constexpr float Ambient = 1.1f, Sun = 1.4f;
        const float length = std::sqrt(0.4f * 0.4f + 0.3f * 0.3f + 0.8f * 0.8f);
        Harmonics even{};
        AddSky(even, {Ambient, Ambient, Ambient}, {Ambient, Ambient, Ambient}, 1);
        return Packed({0.4f / length, 0.3f / length, 0.8f / length}, {Sun, Sun, Sun}, even, 1);
    }

    Light Between(const Light& from, const Light& to, float share) {
        const float fromStrength = Brightness(from.color) * (1 - share), toStrength = Brightness(to.color) * share;
        const auto direction = [&](const std::array<float, 3>& a, const std::array<float, 3>& b) {
            std::array<float, 3> along{};
            for (std::size_t axis = 0; axis < 3; ++axis)
                along[axis] = a[axis] * fromStrength + b[axis] * toStrength;
            const float length = std::sqrt(along[0] * along[0] + along[1] * along[1] + along[2] * along[2]);
            if (length < 1e-5f) return share < 0.5f ? a : b;
            for (float& axis : along)
                axis /= length;
            return along;
        };

        Light light;
        light.toLight = direction(from.toLight, to.toLight);
        light.toShadowLight = direction(from.toShadowLight, to.toShadowLight);
        for (std::size_t channel = 0; channel < 3; ++channel) {
            light.color[channel] = std::lerp(from.color[channel], to.color[channel], share);
            light.shadow[channel] = std::lerp(from.shadow[channel], to.shadow[channel], share);
        }
        for (std::size_t row = 0; row < light.harmonics.size(); ++row)
            for (std::size_t column = 0; column < light.harmonics[row].size(); ++column)
                light.harmonics[row][column] = std::lerp(from.harmonics[row][column], to.harmonics[row][column], share);
        return light;
    }

    Field::Field(std::vector<Sample> samples, std::vector<Sun> suns, std::vector<Sky> skies, std::vector<Lamp> lamps, const Settings& settings) : samples_(std::move(samples)), suns_(std::move(suns)), skies_(std::move(skies)), lamps_(std::move(lamps)), settings_(settings) {
        if (lamps_.size() > MostLamps) {
            const auto reach = [](const Lamp& lamp) { return lamp.radius * (std::max)({lamp.color[0], lamp.color[1], lamp.color[2]}); };
            std::partial_sort(lamps_.begin(), lamps_.begin() + MostLamps, lamps_.end(), [&reach](const Lamp& a, const Lamp& b) { return reach(a) > reach(b); });
            lamps_.resize(MostLamps);
        }

        // Far enough for any map; a reach beyond the last grid still finds every place through its few cells there.
        constexpr std::size_t MostGrids = 12;
        directional_.resize(samples_.size());
        for (std::uint32_t index = 0; index < samples_.size(); ++index) {
            const Sample& sample = samples_[index];
            AddFrom(directional_[index], sample.indirectFrom, sample.indirect, 1);
            AddFrom(directional_[index], sample.environmentFrom, sample.environment, 1);
            std::size_t level = 0;
            while (level + 1 < MostGrids && sample.radius > CellSize * WidestCells * static_cast<float>(1u << level))
                ++level;
            while (grids_.size() <= level)
                grids_.push_back({CellSize * static_cast<float>(1u << grids_.size()), {}});
            Grid& grid = grids_[level];
            std::int64_t low[3], high[3];
            for (std::size_t axis = 0; axis < 3; ++axis) {
                low[axis] = CellOf(sample.where[axis] - sample.radius, grid.cellSize);
                high[axis] = CellOf(sample.where[axis] + sample.radius, grid.cellSize);
            }
            for (std::int64_t x = low[0]; x <= high[0]; ++x)
                for (std::int64_t y = low[1]; y <= high[1]; ++y)
                    for (std::int64_t z = low[2]; z <= high[2]; ++z)
                        grid.cells.emplace_back(CellKey(x, y, z), index);
        }
        for (Grid& grid : grids_) {
            std::sort(grid.cells.begin(), grid.cells.end());
            grid.cells.shrink_to_fit();
        }
    }

    template<typename Visit>
    void Field::Near(const std::array<float, 3>& where, Visit&& visit) const {
        const auto consider = [&](std::uint32_t index) {
            const Sample& sample = samples_[index];
            const float x = sample.where[0] - where[0], y = sample.where[1] - where[1], z = sample.where[2] - where[2];
            const float distanceSquared = x * x + y * y + z * z, reachSquared = sample.radius * sample.radius;
            // No weight at a sample's reach, so the sum has no step there, and more from a finer sample.
            if (distanceSquared < reachSquared) visit(index, (1 - distanceSquared / reachSquared) / reachSquared);
        };

        for (const Grid& grid : grids_) {
            const std::uint64_t key = CellKey(CellOf(where[0], grid.cellSize), CellOf(where[1], grid.cellSize), CellOf(where[2], grid.cellSize));
            for (auto at = std::lower_bound(grid.cells.begin(), grid.cells.end(), std::pair<std::uint64_t, std::uint32_t>{key, 0}); at != grid.cells.end() && at->first == key; ++at)
                consider(at->second);
        }
    }

    std::optional<Field::SunsSeen> Field::SunsSeenFrom(const ShotFlight::Collision& world, const std::array<float, 3>& where) const {
        SunsSeen seen{};
        bool any = false;
        for (std::size_t sun = 0; sun < (std::min)(suns_.size(), MostSuns); ++sun) {
            if (!suns_[sun].traced) continue;
            seen[sun] = SeenFrom(world, where, suns_[sun].toLight);
            any = true;
        }
        return any ? std::optional(seen) : std::nullopt;
    }

    Light Field::At(const std::array<float, 3>& where, Receiver receiver, const SunsSeen* seenHere) const {
        const bool character = receiver == Receiver::Character;
        Harmonics light{};
        std::array<float, MostSuns> seen{};
        const std::size_t suns = (std::min)(suns_.size(), MostSuns);
        const auto traced = [this](std::size_t sun) { return suns_[sun].castsShadows && !suns_[sun].seen.empty(); };
        // How much of each lamp is in sight, as the samples around tell it: at one place, and over all of them.
        const std::size_t lamps = lampStarts_.empty() ? 0 : lamps_.size();
        std::array<float, MostLamps> lampAll{};
        std::array<float, MostLamps> lampWide{};
        std::array<float, MostLamps> lampSeen{};
        std::array<std::uint8_t, MostLamps> lampsNear{};
        for (auto* each : {&lampAll, &lampWide, &lampSeen})
            std::fill_n(each->begin(), lamps, 0.0f);
        // A character leaps out of the map's ordinary samples, which lie near its floors, in a blink. Its light is
        // taken down to its feet as well as at its middle, so that the change is spread over its own height.
        const int places = character ? UprightPlaces : receiver == Receiver::Placed ? 1 : 0;
        for (int place = 0; place < places; ++place) {
            const std::array<float, 3> at{where[0], where[1], where[2] - UprightStep * static_cast<float>(place)};
            const float part = 1.0f / static_cast<float>(places);
            // What the samples in reach add up to, as the engine weighs them, and the same of the far-reaching ones
            // alone, which is what is left where the ordinary ones end.
            struct Gathered {
                Harmonics volume{};
                float total = 0;
                std::array<float, MostSuns> seen{};
            } all, wide;
            float covered = 0;
            std::size_t nearCount = 0;
            Near(at, [&](std::uint32_t index, float weight) {
                const Sample& sample = samples_[index];
                // A character takes less of the map's light than the map does, and more of it from a direction.
                const float brightness = !character ? 1 : sample.shadowed ? settings_.shadowedBrightness : settings_.litBrightness;
                const float contrast = !character ? 1 : sample.shadowed ? settings_.shadowedContrast : settings_.litContrast;
                const float even = contrast > 0 ? weight * brightness / contrast : 0;
                const bool farReaching = sample.radius > CellSize * WidestCells;
                if (!farReaching) covered += weight * sample.radius * sample.radius;
                for (Gathered* into : {&all, farReaching ? &wide : nullptr}) {
                    if (!into) continue;
                    const float directionalWeight = weight * brightness * contrast;
                    for (std::size_t channel = 0; channel < 3; ++channel) {
                        for (std::size_t band = 0; band < 9; ++band)
                            into->volume[channel][band] += directional_[index][channel][band] * directionalWeight;
                        into->volume[channel][0] += Band0 * sample.ambient[channel] * even;
                    }
                    into->total += weight;
                    for (std::size_t sun = 0; sun < suns; ++sun)
                        if (!suns_[sun].seen.empty()) into->seen[sun] += weight * suns_[sun].seen[index];
                }
                if (!lamps) return;
                for (std::uint32_t listed = lampStarts_[index]; listed < lampStarts_[index + 1]; ++listed) {
                    const std::uint8_t lamp = lampsSeen_[listed];
                    if (lampAll[lamp] == 0) lampsNear[nearCount++] = lamp;
                    lampAll[lamp] += weight;
                    if (farReaching) lampWide[lamp] += weight;
                }
            });
            // The engine's answer wherever an ordinary sample is well in reach. Its weights let the last of them go
            // within a hand's width of its reach, a step the engine hides by changing over time; here the way out
            // is spread over the last part of that reach instead, so the light stays a matter of place alone.
            const float inside = (std::min)(covered / FullyCovered, 1.0f), share = inside * inside * (3 - 2 * inside);
            const auto add = [&](const Gathered& gathered, float amount) {
                if (amount <= 0) return;
                if (gathered.total <= 0) {
                    AddSky(light, settings_.environment, settings_.environment, amount);
                    return;
                }
                for (std::size_t channel = 0; channel < 3; ++channel)
                    for (std::size_t band = 0; band < 9; ++band)
                        light[channel][band] += gathered.volume[channel][band] / gathered.total * amount;
            };

            add(all, share * part);
            add(wide, (1 - share) * part);
            for (std::size_t sun = 0; sun < suns; ++sun) {
                const auto of = [sun](const Gathered& gathered) { return gathered.total > 0 ? gathered.seen[sun] / gathered.total : 1.0f; };
                if (traced(sun)) seen[sun] += (of(all) * share + of(wide) * (1 - share)) * part;
            }

            // Unlike a sun, a lamp no sample tells of is out of sight.
            for (std::size_t listed = 0; listed < nearCount; ++listed) {
                const std::uint8_t lamp = lampsNear[listed];
                const float ofWide = wide.total > 0 ? lampWide[lamp] / wide.total : 0;
                lampSeen[lamp] += (lampAll[lamp] / all.total * share + ofWide * (1 - share)) * part;
                lampAll[lamp] = lampWide[lamp] = 0;
            }
        }
        const bool skyOnly = receiver == Receiver::ThrownUnderSky;
        for (std::size_t sun = 0; sun < suns && !skyOnly; ++sun) {
            if (seenHere && places && traced(sun) && suns_[sun].traced) seen[sun] = (*seenHere)[sun];
            AddFrom(light, suns_[sun].toLight, suns_[sun].color, traced(sun) && places ? seen[sun] : 1);
        }
        for (std::size_t lamp = 0; lamp < lamps; ++lamp) {
            if (lampSeen[lamp] <= 0) continue;
            const Arriving arriving = ArrivingFrom(lamps_[lamp], where);
            if (arriving.share > 0) AddFrom(light, arriving.from, lamps_[lamp].color, arriving.share * lampSeen[lamp]);
        }
        for (const Sky& sky : skies_)
            AddSky(light, sky.upper, sky.lower, 1);

        // The engine takes the strongest direction out as one light and leaves the rest as harmonics.
        std::array<float, 9> brightness{};
        for (std::size_t band = 0; band < 9; ++band)
            brightness[band] = Brightness({light[0][band], light[1][band], light[2][band]});
        std::array<float, 3> toLight{-brightness[3], -brightness[1], brightness[2]};
        const float lengthSquared = toLight[0] * toLight[0] + toLight[1] * toLight[1] + toLight[2] * toLight[2];
        const float contrast = character ? settings_.lightingContrast : 1;
        Color color{}, shadow{1, 1, 1};
        if (lengthSquared >= 1e-10f && !skyOnly) {
            const float length = std::sqrt(lengthSquared);
            for (float& axis : toLight)
                axis /= length;
            const auto basis = Basis(toLight);
            float basisSquared = 0;
            for (const float value : basis)
                basisSquared += value * value;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                float along = 0;
                for (std::size_t band = 0; band < 9; ++band)
                    along += light[channel][band] * basis[band];
                const float strength = (std::max)(along / basisSquared, 0.0f);
                for (std::size_t band = 0; band < 9; ++band)
                    light[channel][band] -= basis[band] * strength;
                color[channel] = strength * contrast;
                // What the shadow leaves is the even part of the rest out of all of it, and never more than the engine's limit.
                const float even = (std::max)(light[channel][0] * Band0, 0.0f);
                shadow[channel] = even + strength > 1e-6f ? (std::min)(even / (even + strength), MostLeftInShadow) : 1;
            }
        } else {
            toLight = {0, 0, 1};
        }

        Light packed = Packed(toLight, color, light, contrast > 0 ? 1 / contrast : 1);
        packed.shadow = shadow;
        packed.toShadowLight = toLight;
        if (packed.toShadowLight[2] < LowestShadowLight) {
            packed.toShadowLight[2] = LowestShadowLight;
            const auto& d = packed.toShadowLight;
            const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            for (float& axis : packed.toShadowLight)
                axis /= length;
        }
        return packed;
    }

    bool Field::WantsShadows() const {
        if (samples_.empty()) return false;
        return (!lamps_.empty() && lampStarts_.empty()) || std::any_of(suns_.begin(), suns_.end(), [](const Sun& sun) { return sun.castsShadows && sun.seen.empty(); });
    }

    std::shared_ptr<const Field> Field::WithShadows(const ShotFlight::Collision& world) const {
        auto shadowed = std::make_shared<Field>(*this);
        for (Sun& sun : shadowed->suns_) {
            if (!sun.castsShadows) continue;
            sun.seen.resize(samples_.size());
            std::size_t sunlit = 0;
            for (std::size_t index = 0; index < samples_.size(); ++index) {
                const auto& where = samples_[index].where;
                const Position from{where[0], where[1], where[2]};
                const Position to{from.x + sun.toLight[0] * SunDistance, from.y + sun.toLight[1] * SunDistance, from.z + sun.toLight[2] * SunDistance};
                const bool seen = !world.Trace(from, to);
                sun.seen[index] = seen ? 1.0f : 0.0f;
                sunlit += seen;
            }
            sun.traced = static_cast<float>(sunlit) >= LeastSunlitShare * static_cast<float>(samples_.size());
            if (!sun.traced) std::fill(sun.seen.begin(), sun.seen.end(), 1.0f);
        }
        if (lamps_.empty()) return shadowed;
        // The engine looks from a character to the lamp itself. Here each sample the lamp reaches looks for it once.
        shadowed->lampStarts_.reserve(samples_.size() + 1);
        for (const Sample& sample : samples_) {
            shadowed->lampStarts_.push_back(static_cast<std::uint32_t>(shadowed->lampsSeen_.size()));
            for (std::size_t lamp = 0; lamp < lamps_.size(); ++lamp) {
                const Lamp& lit = lamps_[lamp];
                const Arriving arriving = ArrivingFrom(lit, sample.where);
                if (arriving.share * (std::max)({lit.color[0], lit.color[1], lit.color[2]}) < FaintestLamp) continue;
                if (lit.castsShadows) {
                    const double length = arriving.distance - (std::min)(LampFitting, arriving.distance * 0.5f);
                    const Position from{sample.where[0], sample.where[1], sample.where[2]};
                    if (world.Trace(from, {from.x + arriving.from[0] * length, from.y + arriving.from[1] * length, from.z + arriving.from[2] * length})) continue;
                }
                shadowed->lampsSeen_.push_back(static_cast<std::uint8_t>(lamp));
            }
        }

        shadowed->lampStarts_.push_back(static_cast<std::uint32_t>(shadowed->lampsSeen_.size()));
        shadowed->lampsSeen_.shrink_to_fit();
        return shadowed;
    }

    std::size_t Field::Bytes() const {
        std::size_t bytes = samples_.size() * sizeof(Sample) + directional_.size() * sizeof(directional_[0]) + lamps_.size() * sizeof(Lamp) + lampStarts_.size() * sizeof(std::uint32_t) + lampsSeen_.size();
        for (const Grid& grid : grids_)
            bytes += grid.cells.size() * sizeof(grid.cells[0]);
        for (const Sun& sun : suns_)
            bytes += sun.seen.size() * sizeof(float);
        return bytes;
    }

    namespace {
        using Text::Lower;

        Color Linear(const std::array<std::uint8_t, 4>& bgra, float brightness) {
            const auto channel = [&](std::size_t at) { return std::pow(bgra[at] / 255.0f, 2.2f) * brightness; };
            return {channel(2), channel(1), channel(0)};
        }

        // A colour with a shared exponent, as the light volume stores radiance.
        Color Radiance(const std::uint8_t* bgre) {
            if (bgre[3] == 0) return {};
            const float scale = std::ldexp(1 / 255.0f, bgre[3] - 128);
            return {bgre[2] * scale, bgre[1] * scale, bgre[0] * scale};
        }

        std::array<float, 3> Direction(std::uint8_t theta, std::uint8_t phi) {
            const float down = theta / 255.0f * Pi, around = (phi / 255.0f * 2 - 1) * Pi;
            return {std::sin(down) * std::cos(around), std::sin(down) * std::sin(around), std::cos(down)};
        }

        void ReadFloat(const PackageObjects::Property& property, float& out) {
            if (property.value.size() == 4) std::memcpy(&out, property.value.data(), 4);
        }

        void ReadColor(const PackageObjects::Property& property, std::array<std::uint8_t, 4>& out) {
            if (property.value.size() == 4) std::memcpy(out.data(), property.value.data(), 4);
        }

        // A level keeps its part of the volume after everything else it holds: whether there is one, its box, a
        // spacing and the samples, each a place, a reach, two directions as angles, three radiances and a flag.
        // Found by its shape, as what comes before it has no length to skip by, and refused unless every number fits.
        bool ReadVolume(std::span<const std::uint8_t> level, std::vector<Field::Sample>& samples) {
            constexpr std::size_t HeaderBytes = 4 + 25 + 4 + 4;
            constexpr float Furthest = 2e6f;
            for (std::size_t at = 0; at + HeaderBytes <= level.size(); ++at) {
                const auto* found = static_cast<const std::uint8_t*>(std::memchr(level.data() + at, 1, level.size() - HeaderBytes - at + 1));
                if (!found) return false;
                at = static_cast<std::size_t>(found - level.data());
                std::uint32_t present = 0, count = 0;
                float box[6], spacing = 0;
                std::memcpy(&present, level.data() + at, 4);
                std::memcpy(box, level.data() + at + 4, sizeof(box));
                std::memcpy(&spacing, level.data() + at + 4 + 25, 4);
                std::memcpy(&count, level.data() + at + 4 + 25 + 4, 4);
                if (present != 1 || level[at + 4 + 24] != 1 || count == 0 || count > MostSamples || (level.size() - at - HeaderBytes) / SampleBytes < count) continue;
                bool fits = std::isfinite(spacing) && spacing >= 0;
                for (int axis = 0; axis < 3 && fits; ++axis)
                    fits = std::isfinite(box[axis]) && std::isfinite(box[axis + 3]) && box[axis] < box[axis + 3] && std::abs(box[axis]) < Furthest && std::abs(box[axis + 3]) < Furthest;
                if (!fits) continue;
                std::vector<Field::Sample> read(count);
                for (std::uint32_t index = 0; index < count && fits; ++index) {
                    const std::uint8_t* bytes = level.data() + at + HeaderBytes + index * SampleBytes;
                    Field::Sample& sample = read[index];
                    std::memcpy(sample.where.data(), bytes, 12);
                    std::memcpy(&sample.radius, bytes + 12, 4);
                    fits = std::isfinite(sample.radius) && sample.radius > 0 && sample.radius < Furthest && bytes[32] <= 1;
                    for (const float axis : sample.where)
                        fits = fits && std::isfinite(axis) && std::abs(axis) < Furthest;
                    sample.indirectFrom = Direction(bytes[16], bytes[17]);
                    sample.environmentFrom = Direction(bytes[18], bytes[19]);
                    sample.indirect = Radiance(bytes + 20);
                    sample.environment = Radiance(bytes + 24);
                    sample.ambient = Radiance(bytes + 28);
                    sample.shadowed = bytes[32] != 0;
                }
                if (!fits) continue;
                samples.insert(samples.end(), read.begin(), read.end());
                return true;
            }
            return false;
        }

        struct LightFacts {
            float brightness = 1, lowerBrightness = 0;
            // A lamp's, by the engine's defaults. The cone's angles are in degrees.
            float radius = 1024, falloff = 2, innerCone = 0, outerCone = 44;
            std::array<std::uint8_t, 4> color{255, 255, 255, 0}, lowerColor{255, 255, 255, 0};
            bool enabled = true, composited = true, compositeChannel = true, castShadows = true, castStaticShadows = true;
            // The light environment's trace hands the light to the line check, so only what the light lights stops it. The
            // map's meshes are in the static channel alone: a light kept out of it, as most maps' character sun, reaches
            // characters behind walls.
            bool staticChannel = true;
            bool ShadowedByMap() const {
                return castShadows && castStaticShadows && staticChannel;
            }
        };

        std::optional<LightFacts> ReadLight(const GamePackage::Package& package, const GamePackage::Export& entry, const Bytes& data, bool sky) {
            LightFacts facts;
            // The engine's sky lights cast none.
            facts.castShadows = !sky;
            const bool read = PackageObjects::ReadComponentProperties(package, entry, data, [&](const PackageObjects::Property& property) {
                if (property.name == "brightness") ReadFloat(property, facts.brightness);
                if (property.name == "lowerbrightness") ReadFloat(property, facts.lowerBrightness);
                if (property.name == "radius") ReadFloat(property, facts.radius);
                if (property.name == "falloffexponent") ReadFloat(property, facts.falloff);
                if (property.name == "innerconeangle") ReadFloat(property, facts.innerCone);
                if (property.name == "outerconeangle") ReadFloat(property, facts.outerCone);
                if (property.name == "lightcolor") ReadColor(property, facts.color);
                if (property.name == "lowercolor") ReadColor(property, facts.lowerColor);
                if (property.name == "benabled") facts.enabled = property.flag;
                if (property.name == "ballowcompositingintodle") facts.composited = property.flag;
                if (property.name == "castshadows") facts.castShadows = property.flag;
                if (property.name == "caststaticshadows") facts.castStaticShadows = property.flag;
                if (property.name != "lightingchannels") return;
                GamePackage::Reader members(property.value);
                PackageObjects::ReadProperties(package, members, [&facts](const PackageObjects::Property& member) {
                    if (member.name == "compositedynamic") facts.compositeChannel = member.flag;
                    if (member.name == "static") facts.staticChannel = member.flag;
                });
            });
            if (!read) return std::nullopt;
            return facts;
        }

        Field::Settings ReadSettings(const GamePackage::Package& package, const GamePackage::Export& entry, const Bytes& data) {
            Field::Settings settings;
            std::array<std::uint8_t, 4> environmentColor{};
            float environmentIntensity = 1;
            PackageObjects::ReadActorProperties(package, entry, data, [&](const PackageObjects::Property& property) {
                if (property.name == "characterlitindirectbrightness") ReadFloat(property, settings.litBrightness);
                if (property.name == "characterlitindirectcontrastfactor") ReadFloat(property, settings.litContrast);
                if (property.name == "charactershadowedindirectbrightness") ReadFloat(property, settings.shadowedBrightness);
                if (property.name == "charactershadowedindirectcontrastfactor") ReadFloat(property, settings.shadowedContrast);
                if (property.name == "characterlightingcontrastfactor") ReadFloat(property, settings.lightingContrast);
                if (property.name != "lightmasssettings") return;
                GamePackage::Reader members(property.value);
                PackageObjects::ReadProperties(package, members, [&](const PackageObjects::Property& member) {
                    if (member.name == "environmentcolor") ReadColor(member, environmentColor);
                    if (member.name == "environmentintensity") ReadFloat(member, environmentIntensity);
                });
            });
            settings.environment = Linear(environmentColor, environmentIntensity);
            return settings;
        }

        // The tool's world matrix of a light, whose own X axis is the way it shines, with the game's Y and Z swapped.
        std::optional<std::array<float, 3>> TowardsLight(const Json& matrix) {
            if (!matrix.is_array() || matrix.size() != 16 || !matrix[0].is_number() || !matrix[1].is_number() || !matrix[2].is_number()) return std::nullopt;
            const double x = matrix[0].get<double>(), y = matrix[2].get<double>(), z = matrix[1].get<double>();
            const double length = std::sqrt(x * x + y * y + z * z);
            if (!(length > 0)) return std::nullopt;
            return std::array<float, 3>{static_cast<float>(-x / length), static_cast<float>(-y / length), static_cast<float>(-z / length)};
        }

        // A lamp from the tool's world matrix, which holds its place in metres, and what its component says. The
        // cone's limits are the engine's.
        std::optional<Field::Lamp> LampFrom(const Json& matrix, const LightFacts& facts, bool spot) {
            const auto toLamp = TowardsLight(matrix);
            if (!toLamp || !matrix[12].is_number() || !matrix[13].is_number() || !matrix[14].is_number()) return std::nullopt;
            constexpr float UnitsPerMetre = 100, WidestCone = 89, Degrees = Pi / 180;
            Field::Lamp lamp;
            lamp.where = {matrix[12].get<float>() * UnitsPerMetre, matrix[14].get<float>() * UnitsPerMetre, matrix[13].get<float>() * UnitsPerMetre};
            lamp.along = {-(*toLamp)[0], -(*toLamp)[1], -(*toLamp)[2]};
            lamp.color = Linear(facts.color, facts.brightness);
            lamp.radius = facts.radius;
            lamp.falloff = facts.falloff;
            lamp.castsShadows = facts.ShadowedByMap();
            if (spot) {
                const float inner = std::clamp(facts.innerCone, 0.0f, WidestCone) * Degrees;
                lamp.innerCosine = std::cos(inner);
                lamp.outerCosine = std::cos(std::clamp(facts.outerCone * Degrees, inner + 0.001f, WidestCone * Degrees + 0.001f));
            }
            if (!(lamp.radius > 0) || !std::isfinite(lamp.radius) || !std::isfinite(lamp.falloff) || (std::max)({lamp.color[0], lamp.color[1], lamp.color[2]}) <= 0) return std::nullopt;
            return lamp;
        }

        Result LoadUntil(const GameFiles::Call& call, const std::string& map, const std::function<bool()>& cancelled) {
            Result result;
            try {
                if (map.empty() || map.find_first_of("\\/:") != std::string::npos) throw std::runtime_error("This map's files were not found.");
                const fs::path mapFile = Runtime::CookedFolder() / (fs::path(map).wstring() + L".upk");
                std::error_code missing;
                if (!fs::exists(mapFile, missing)) throw std::runtime_error("This map's files were not found.");
                auto reply = call("map.scene", {{"path", GameFiles::Utf8(mapFile)}});
                if (!reply.error.empty()) throw std::runtime_error(reply.error);
                const auto levels = reply.result.find("levels");
                if (levels == reply.result.end() || !levels->is_array()) throw std::runtime_error("The map tool gave an answer that could not be read.");

                std::vector<Field::Sample> samples;
                std::vector<Field::Sun> suns;
                std::vector<Field::Sky> skies;
                std::vector<Field::Lamp> lamps;
                Field::Settings settings;
                bool settingsRead = false;
                for (const auto& level : *levels) {
                    if (cancelled()) return {};
                    const auto path = level.find("path"), levelExport = level.find("level"), actors = level.find("actors");
                    if (path == level.end() || !path->is_string()) continue;
                    GamePackage::Package package;
                    const std::string pathText = path->get<std::string>();
                    if (!package.Open(fs::path(std::u8string(pathText.begin(), pathText.end()))) || (package.version & 0xFFFF) != PackageVersion) continue;
                    const auto dataOf = [&package](const Json& number, const char* className) -> std::optional<Bytes> {
                        if (!number.is_number_integer()) return std::nullopt;
                        const auto index = number.get<std::int64_t>();
                        if (index < 0 || static_cast<std::size_t>(index) >= package.exports.size() || package.ClassName(package.exports[static_cast<std::size_t>(index)]) != className) return std::nullopt;
                        return package.ExportData(static_cast<std::size_t>(index));
                    };
                    if (levelExport != level.end())
                        if (const auto data = dataOf(*levelExport, "level")) ReadVolume(*data, samples);
                    if (actors == level.end() || !actors->is_array()) continue;
                    for (const auto& actor : *actors) {
                        if (!settingsRead && Lower(actor.value("class", std::string())) == "worldinfo" && actor.contains("export")) {
                            if (const auto data = dataOf(actor.at("export"), "worldinfo")) {
                                settings = ReadSettings(package, package.exports[actor.at("export").get<std::size_t>()], *data);
                                settingsRead = true;
                            }
                        }
                        const auto parts = actor.find("parts");
                        if (parts == actor.end() || !parts->is_array()) continue;
                        // A lamp that play switches or moves is in a state the files don't tell.
                        const bool fixed = Lower(actor.value("class", std::string())) == "staticlightcollectionactor";
                        for (const auto& part : *parts) {
                            if (part.value("kind", std::string()) != "light" || !part.contains("export")) continue;
                            const std::string kind = part.value("light", std::string()), className = Lower(part.value("class", std::string()));
                            const bool sky = kind == "sky", lamp = fixed && (kind == "point" || kind == "spot");
                            if (!sky && !lamp && kind != "directional") continue;
                            const auto data = dataOf(part.at("export"), className.c_str());
                            const auto facts = data ? ReadLight(package, package.exports[part.at("export").get<std::size_t>()], *data, sky) : std::nullopt;
                            // What the engine composites into a light environment: a light that is on, allows it and is
                            // in the composite channel. A map's baked sun is usually left out and a second one stands in.
                            if (!facts || !facts->enabled || !facts->composited || !facts->compositeChannel) continue;
                            if (sky) {
                                skies.push_back({Linear(facts->color, facts->brightness), Linear(facts->lowerColor, facts->lowerBrightness)});
                            } else if (lamp) {
                                if (const auto placed = LampFrom(part.value("matrix", Json()), *facts, kind == "spot")) lamps.push_back(*placed);
                            } else if (const auto toLight = TowardsLight(part.value("matrix", Json()))) {
                                suns.push_back({*toLight, Linear(facts->color, facts->brightness), facts->ShadowedByMap(), {}});
                            }
                        }
                    }
                }
                if (samples.empty() && suns.empty() && skies.empty()) throw std::runtime_error("This map's light could not be read.");
                result.field = std::make_shared<const Field>(std::move(samples), std::move(suns), std::move(skies), std::move(lamps), settings);
            } catch (const std::exception& problem) {
                result.field = nullptr;
                result.error = problem.what();
            }
            return result;
        }

        class Service {
        public:
            void Request(const std::string& map) {
                std::scoped_lock lock(mutex_);
                if (wanted_ == map) return;
                wanted_ = map;
                result_ = {};
                traced_ = nullptr;
                GameFiles::RunAside([this, map] { Load(GameFiles::CallFromAside(), map); });
            }
            Result Read(const std::shared_ptr<const ShotFlight::Collision>& world) {
                std::scoped_lock lock(mutex_);
                if (world && result_.field && traced_ != result_.field.get() && result_.field->WantsShadows()) {
                    traced_ = result_.field.get();
                    GameFiles::RunAside([this, map = wanted_, field = result_.field, world] {
                        auto shadowed = field->WithShadows(*world);
                        std::scoped_lock lock(mutex_);
                        if (wanted_ == map && result_.field == field) result_.field = std::move(shadowed);
                    });
                }
                return result_;
            }

            void Release() {
                std::scoped_lock lock(mutex_);
                wanted_.clear();
                traced_ = nullptr;
                GameFiles::FreeInBackground(std::move(result_.field));
                result_ = {};
            }

        private:
            void Load(const GameFiles::Call& call, const std::string& map) {
                const auto wanted = [this, &map] {
                    std::scoped_lock lock(mutex_);
                    return wanted_ == map;
                };
                if (!wanted()) return;
                Result result = LoadUntil(call, map, [&wanted] { return !wanted(); });
                std::scoped_lock lock(mutex_);
                if (wanted_ == map) result_ = std::move(result);
            }

            std::mutex mutex_;
            std::string wanted_;
            Result result_;
            const Field* traced_ = nullptr; // The field whose shadows are being worked out, or were.
        };

        // Never destroyed: waiting jobs point at it.
        Service& Instance() {
            static Service* service = new Service;
            return *service;
        }
    } // namespace

    void Request(const std::string& map) {
        Instance().Request(map);
    }

    Result Read(const std::shared_ptr<const ShotFlight::Collision>& world) {
        return Instance().Read(world);
    }

    void Release() {
        Instance().Release();
    }

    Result Load(const GameFiles::Call& call, const std::string& map) {
        return LoadUntil(call, map, [] { return false; });
    }
} // namespace MatchLedger::MapLight
