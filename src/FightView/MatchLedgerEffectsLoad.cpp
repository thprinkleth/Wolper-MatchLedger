#include "FightView/MatchLedgerEffectsInternal.h"

#include <windows.h>

#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>

#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerGlb.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerUpkQuery.h"

namespace MatchLedger::Effects::Detail {
    namespace {
        using UpkQuery::Found;

        std::string Lower(std::string text) {
            return Text::Lower(std::move(text));
        }

        bool Has(const std::string& text, std::string_view part) {
            return text.find(part) != std::string::npos;
        }

        // An event module's EParticleEventType, for the events played back.
        std::optional<Emitter::Moment> MomentOf(const std::string& type) {
            if (Has(type, "spawn")) return Emitter::Moment::Birth;
            if (Has(type, "death")) return Emitter::Moment::Death;
            if (Has(type, "collision")) return Emitter::Moment::Contact;
            return std::nullopt;
        }

        const Json* Field(const Json& properties, std::string_view name) {
            return UpkQuery::PropField(properties, name);
        }

        // A member by reference, as value() would copy it and leave a reference into the copy dangling.
        const Json& Child(const Json& object, const char* key) {
            static const Json none;
            const auto found = object.is_object() ? object.find(key) : object.end();
            return found != object.end() ? *found : none;
        }

        const Json& Properties(const Json& object) {
            static const Json none = Json::array();
            const auto found = object.is_object() ? object.find("properties") : object.end();
            return found != object.end() ? *found : none;
        }

        float Number(const Json* value, float otherwise) {
            return static_cast<float>(UpkQuery::PropNumber(value, otherwise));
        }

        bool Flag(const Json* value, bool otherwise) {
            if (!value || !value->is_object()) return otherwise;
            const auto v = value->find("v");
            return v != value->end() && v->is_boolean() ? v->get<bool>() : otherwise;
        }

        std::string TextValue(const Json* value) {
            if (!value || !value->is_object()) return {};
            const auto v = value->find("v");
            if (v == value->end()) return {};
            if (v->is_string()) return Lower(v->get<std::string>());
            if (v->is_object() && v->contains("path") && v->at("path").is_string()) return Lower(v->at("path").get<std::string>());
            return {};
        }

        const Json& Members(const Json* value) {
            static const Json none = Json::array();
            const Json* members = UpkQuery::PropMembers(value);
            return members ? *members : none;
        }

        std::optional<Found> FindObject(const Call& call, const std::string& name, const char* objectClass) {
            return UpkQuery::FindObjectSoft(call, name, objectClass);
        }

        Curve CurveOf(const Json* value) {
            Curve curve;
            const Json& members = Members(value);
            const Json* table = Field(members, "lookuptable");
            if (!table) return curve;
            const Json& entries = Members(table);
            if (entries.size() < 3) return curve;
            curve.op = static_cast<std::uint8_t>(Number(Field(members, "op"), 1));
            const int chunk = static_cast<int>(Number(Field(members, "lookuptablechunksize"), 1));
            const bool paired = curve.op == 2 || curve.op == 3;
            if (curve.op < 1 || curve.op > 3) curve.op = 1;
            curve.width = static_cast<std::uint8_t>(paired ? chunk / 2 : chunk);
            if (curve.width != 1 && curve.width != 3) return {};
            curve.start = Number(Field(members, "lookuptablestarttime"), 0);
            curve.scale = Number(Field(members, "lookuptabletimescale"), 0);
            curve.lock = static_cast<std::uint8_t>(Number(Field(members, "type"), 0));
            for (std::size_t i = 2; i < entries.size(); ++i)
                curve.values.push_back(Number(&entries[i], 0));
            const std::size_t whole = static_cast<std::size_t>(curve.width) * (paired ? 2 : 1);
            curve.values.resize(curve.values.size() / whole * whole);
            return curve;
        }

        // The seconds a curve's table runs to, where it holds its last value from; 0 for one that never changes.
        float CurveEnd(const Curve& curve) {
            const std::size_t chunk = curve.Chunk();
            const std::size_t entries = curve.values.size() / chunk;
            bool changes = false;
            for (std::size_t i = chunk; i < entries * chunk && !changes; ++i)
                changes = curve.values[i] != curve.values[i - chunk];
            return changes && curve.scale > 0 ? curve.start + static_cast<float>(entries - 1) / curve.scale : 0;
        }

        // The seconds from which on a curve that changes stays below `level`, or Never.
        float StaysBelow(const Curve& curve, float level) {
            constexpr int Steps = 64;
            const float changesUntil = CurveEnd(curve);
            float from = Never;
            for (int step = Steps; changesUntil > 0 && step > 0; --step) {
                const float time = changesUntil * static_cast<float>(step) / Steps;
                if (FloatAt(curve, time, 0) >= level) break;
                from = time;
            }
            return from;
        }

        // Where an emitter's rate changes over its loop, the particles it has made by each step through it: the engine adds
        // rate times scale each tick (ParticleModuleSpawn), so one that starts at nothing makes its first particles late.
        void SumChangingRate(Emitter& emitter) {
            const float until = (std::min)(emitter.duration, (std::max)(CurveEnd(emitter.rate), CurveEnd(emitter.rateScale)));
            if (until <= 0) return;
            const auto rateAt = [&emitter](float time) { return (std::max)(0.0f, FloatAt(emitter.rate, time, 0) * FloatAt(emitter.rateScale, time, 1)); };
            // Twice as fine as the tables' usual twenty entries a second.
            const int steps = std::clamp(static_cast<int>(std::ceil(until * 40)), 8, 256);
            const float each = until / static_cast<float>(steps);
            emitter.made.assign(static_cast<std::size_t>(steps) + 1, 0.0f);
            for (int step = 1; step <= steps; ++step)
                emitter.made[static_cast<std::size_t>(step)] = emitter.made[static_cast<std::size_t>(step) - 1] + (rateAt(each * static_cast<float>(step - 1)) + rateAt(each * static_cast<float>(step))) / 2 * each;
            emitter.madeUntil = until;
            emitter.madeAfter = rateAt(until);
        }

        // Has an emitter draw no more than `most` of its particles where more can be alive. Without an order, the engine draws
        // the first of its list, in which a new one takes the place of each that dies: some of every age.
        void LimitDrawn(Emitter& emitter, float most) {
            if (emitter.kind == Kind::Ribbon || emitter.kind == Kind::Beam) return;
            const auto highest = [](const Curve& curve, float otherwise) { return curve.Present() ? *std::max_element(curve.values.begin(), curve.values.end()) : otherwise; };
            const float rate = highest(emitter.rate, 0) * highest(emitter.rateScale, 1);
            float burst = 0;
            for (const Burst& each : emitter.bursts)
                burst += static_cast<float>(each.count);
            float alive = (std::min)(rate * LongestLife(emitter) + burst, static_cast<float>(MostPerEmitter));
            if (emitter.loops > 0) {
                const float made = emitter.made.empty() ? rate * emitter.duration : emitter.made.back() + (emitter.duration - emitter.madeUntil) * emitter.madeAfter;
                alive = (std::min)(alive, (made + burst) * static_cast<float>(emitter.loops));
            }
            if (alive <= most) return;
            if (emitter.kind == Kind::Sprite && emitter.order != Emitter::Order::Born)
                emitter.mostDrawn = static_cast<int>(most);
            else
                emitter.shareDrawn = most / alive;
        }

        // A multiplier over relative life summed from its start at even steps, for how far a rate it scales has carried a
        // particle by then. Empty for no curve.
        std::vector<std::array<float, 3>> LifeIntegral(const Curve& multiplier) {
            if (!multiplier.Present()) return {};
            std::vector<std::array<float, 3>> sums{{0, 0, 0}};
            Vec3 sum;
            Vec3 previous = VectorAt(multiplier, 0, {1, 1, 1});
            for (int i = 1; i <= LifeIntegralSteps; ++i) {
                const Vec3 next = VectorAt(multiplier, static_cast<float>(i) / LifeIntegralSteps, {1, 1, 1});
                sum = sum + (previous + next) * (0.5f / LifeIntegralSteps);
                previous = next;
                sums.push_back({sum.x, sum.y, sum.z});
            }
            return sums;
        }

        // How far a particle has got at the same steps whose speed has grown to `speeds`, evenly with its life when there are
        // none, and is scaled by a multiplier over that life.
        std::vector<std::array<float, 3>> ReachOf(const std::vector<std::array<float, 3>>& speeds, const Curve& multiplier) {
            const auto speedAt = [&](int step) {
                const float share = static_cast<float>(step) / LifeIntegralSteps;
                const Vec3 by = VectorAt(multiplier, share, {1, 1, 1});
                if (speeds.empty()) return by * share;
                const auto& speed = speeds[static_cast<std::size_t>(step)];
                return Vec3{speed[0] * by.x, speed[1] * by.y, speed[2] * by.z};
            };

            std::vector<std::array<float, 3>> reached{{0, 0, 0}};
            Vec3 sum;
            for (int i = 1; i <= LifeIntegralSteps; ++i) {
                sum = sum + (speedAt(i - 1) + speedAt(i)) * (0.5f / LifeIntegralSteps);
                reached.push_back({sum.x, sum.y, sum.z});
            }
            return reached;
        }

        // A multiplier over relative life on top of those of the modules before it.
        void MultiplyBy(Curve& curve, Curve by) {
            if (!curve.Present()) curve = std::exchange(by, {});
            if (!by.Present()) return;
            Curve both;
            both.width = 3;
            both.scale = LifeIntegralSteps;
            for (int i = 0; i <= LifeIntegralSteps; ++i) {
                const float share = static_cast<float>(i) / LifeIntegralSteps;
                const Vec3 value = Times(VectorAt(curve, share, {}), VectorAt(by, share, {}));
                both.values.insert(both.values.end(), {value.x, value.y, value.z});
            }
            curve = std::move(both);
        }

        // Every distribution object an emitter's modules name, by the tool's reference and path: those the cook left without
        // a baked table.
        void FindDistributions(const Json& value, std::map<int, std::string>& found) {
            if (value.is_object()) {
                const auto cls = value.find("class");
                if (cls != value.end() && cls->is_string() && Lower(cls->get<std::string>()).starts_with("distribution") && value.contains("ref") && value.contains("path")) {
                    found.emplace(value.value("ref", 0), Lower(value.value("path", std::string())));
                    return;
                }
            }
            if (value.is_structured())
                for (const auto& child : value)
                    FindDistributions(child, found);
        }

        // A field of a distribution object: its number, or its vector's X, Y and Z. Empty where the object doesn't store it.
        std::vector<float> AxesOf(const Json& properties, std::string_view field) {
            const Json* value = Field(properties, field);
            if (!value || !value->is_object()) return {};
            if (const auto number = value->find("v"); number != value->end() && number->is_number()) return {number->get<float>()};
            std::vector<float> axes;
            for (const char* axis : {"X", "Y", "Z"})
                for (const auto& channel : Members(value))
                    if (channel.value("name", std::string()) == axis && channel.contains("elems") && channel.at("elems").is_array() && !channel.at("elems").empty()) axes.push_back(Number(&channel.at("elems").at(0), 0));
            return axes;
        }

        // What the engine asks a distribution object itself for that has no table (bCanBeBaked, and every UniformRange), as
        // the ring the lines of Vatu's dash start on. None for a parameter's or one with a curve.
        std::optional<Curve> UnbakedCurve(const Json& object) {
            const std::string kind = Lower(object.value("class", std::string()));
            const Json& properties = Properties(object);
            Curve curve;
            curve.width = Has(kind, "vector") ? 3 : 1;
            const auto add = [&](std::string_view field) {
                std::vector<float> axes = AxesOf(properties, field);
                axes.resize(curve.width, 0.0f);
                curve.values.insert(curve.values.end(), axes.begin(), axes.end());
            };

            if (kind.ends_with("uniformrange")) {
                curve.op = Curve::EitherRange;
                for (const std::string_view field : {"maxlow", "maxhigh", "minlow", "minhigh"})
                    add(field);
            } else if (kind.ends_with("uniform")) {
                curve.op = 2;
                add("min");
                add("max");
            } else if (kind.ends_with("constant")) {
                add("constant");
            } else {
                return std::nullopt;
            }
            return curve;
        }

        // How a parameter distribution takes its parameter on one of its axes.
        Fed TakenBy(const Json& properties, std::size_t axis) {
            Fed fed;
            fed.direct = Has(TextValue(Field(properties, "parammode")), "direct");
            const std::pair<const char*, float*> ends[] = {{"mininput", &fed.lowIn}, {"maxinput", &fed.highIn}, {"minoutput", &fed.lowOut}, {"maxoutput", &fed.highOut}};
            for (const auto& [field, end] : ends)
                if (const auto axes = AxesOf(properties, field); !axes.empty()) *end = axes[(std::min)(axis, axes.size() - 1)];
            return fed;
        }

        // The value a parameter distribution takes while the game hasn't set its parameter. The game sets some by name at run
        // time, mostly an area's radius, and never sets others; either way their effects are authored to look right with it.
        struct ParameterValue {
            std::vector<float> axes;
            bool given = false; // Set by the caller rather than the distribution's constant.
        };

        std::optional<ParameterValue> ParameterConstant(const Json& object, const std::map<std::string, float>& set) {
            const Json& properties = Properties(object);
            const Json* constant = Field(properties, "constant");
            const auto given = set.find(TextValue(Field(properties, "parametername")));
            const bool stored = constant && constant->is_object();
            if (!stored && given == set.end()) return std::nullopt;
            // A constant left at its default of zero isn't stored.
            const bool vector = Has(Lower(object.value("class", std::string())), "vector");
            std::vector<float> axes = stored ? AxesOf(properties, "constant") : std::vector<float>(vector ? 3 : 1, 0.0f);
            if (axes.size() != 1 && axes.size() != 3) return std::nullopt;
            if (given == set.end()) return ParameterValue{axes};
            for (std::size_t axis = 0; axis < axes.size(); ++axis)
                axes[axis] = TakenBy(properties, axis).Of(given->second);
            return ParameterValue{axes, true};
        }

        // A colour value as the tool writes a linear colour or a vector: R, G and B (or X, Y and Z) each a one-element list.
        std::optional<Tint> ColorOf(const Json* value) {
            Tint tint{};
            int found = 0;
            for (const auto& channel : Members(value)) {
                const std::string name = channel.value("name", std::string());
                const auto elems = channel.find("elems");
                if (elems == channel.end() || !elems->is_array() || elems->empty()) continue;
                const float v = Number(&elems->at(0), 0);
                if (name == "R" || name == "X") tint[0] = v, ++found;
                if (name == "G" || name == "Y") tint[1] = v, ++found;
                if (name == "B" || name == "Z") tint[2] = v, ++found;
            }
            if (found != 3) return std::nullopt;
            return tint;
        }

        // An instance's colour parameter. A time-varying instance's parameter with a curve takes the curve, whatever its
        // constant says, which is often stale. The curve's start, as it shows when laid down.
        std::optional<Tint> ParameterColor(const Json& members) {
            const Json& points = Members(Field(Members(Field(members, "parametervaluecurve")), "points"));
            if (!points.empty())
                if (const auto start = ColorOf(Field(Members(&points.front()), "outval"))) return start;
            return ColorOf(Field(members, "parametervalue"));
        }

        // The colour a material's own parameters give it: of its colour parameters, the one first by name, the instance's
        // value over its parents' defaults. Effect materials multiply the particle's colour by it, and a team's version of a
        // material differs in it alone. Scaled to at most 1, as the picture has no range above white.
        std::optional<Tint> ReadTint(const Call& call, const std::string& material, std::set<std::string>& opened) {
            constexpr int Deepest = 4;
            std::map<std::string, Tint> colors;
            std::string name = material;
            for (int depth = 0; depth < Deepest && !name.empty() && name != "none"; ++depth) {
                auto found = FindObject(call, name, "MaterialInstanceConstant");
                for (const char* objectClass : {"MaterialInstanceTimeVarying", "Material"})
                    if (!found) found = FindObject(call, name, objectClass);
                if (!found) break;
                opened.insert(found->package);
                auto reply = call("object.get", {{"path", found->package}, {"index", found->index}});
                if (!reply.error.empty()) break;
                const Json& properties = Properties(reply.result);
                for (const auto& entry : Members(Field(properties, "vectorparametervalues"))) {
                    const Json& members = Members(&entry);
                    const std::string parameter = TextValue(Field(members, "parametername"));
                    if (const auto color = ParameterColor(members); color && Has(parameter, "col")) colors.try_emplace(parameter, *color);
                }
                for (const auto& expression : Members(Field(properties, "expressions"))) {
                    const auto v = expression.find("v");
                    if (v == expression.end() || !v->is_object() || !Has(Lower(v->value("class", std::string())), "vectorparameter")) continue;
                    // The tool's references are one above the export index.
                    auto parameter = call("object.get", {{"path", found->package}, {"index", v->value("ref", 0) - 1}});
                    if (!parameter.error.empty()) continue;
                    const Json& fields = Properties(parameter.result);
                    const std::string named = TextValue(Field(fields, "parametername"));
                    if (const auto color = ColorOf(Field(fields, "defaultvalue")); color && Has(named, "col")) colors.try_emplace(named, *color);
                }
                name = TextValue(Field(properties, "parent"));
            }
            if (colors.empty()) return std::nullopt;
            Tint tint = colors.begin()->second;
            const float brightest = (std::max)({tint[0], tint[1], tint[2]});
            if (brightest <= 0) return std::nullopt;
            for (auto& channel : tint)
                channel = (std::max)(channel, 0.0f) / (std::max)(brightest, 1.0f);
            return tint;
        }

        bool IsMeshEmitter(const Json& emitter) {
            const auto lods = emitter.find("lods");
            if (lods == emitter.end() || !lods->is_array() || lods->empty()) return false;
            const auto type = lods->at(0).find("typeData");
            return type != lods->at(0).end() && type->is_object() && Lower(type->value("class", std::string())) == "particlemoduletypedatamesh";
        }

        // The tool names a system's materials and meshes as their package spells them, which TgGame's own systems (a
        // mount's hoof dust, the lobby's chests) do in mixed case, as they do their classes.
        void LowerKeys(Json& system, const char* key) {
            const auto found = system.find(key);
            if (found == system.end() || !found->is_object()) return;
            Json lowered = Json::object();
            for (auto& [name, value] : found->items())
                lowered[Lower(name)] = std::move(value);
            *found = std::move(lowered);
        }

        // A system's name may carry parameters the game sets on it: "name?parameter=value&parameter=value".

        void MaskIntoAlpha(Mip& level, int known) {
            const std::size_t pixels = static_cast<std::size_t>(level.width) * level.height;
            std::array<double, 4> mean{}, edge{};
            std::size_t edgePixels = 0;
            const unsigned band = (std::max)(1u, level.height / 32);
            for (unsigned y = 0; y < level.height; ++y)
                for (unsigned x = 0; x < level.width; ++x) {
                    const std::uint8_t* p = &level.rgba[(static_cast<std::size_t>(y) * level.width + x) * 4];
                    const bool onEdge = y < band || y >= level.height - band;
                    edgePixels += onEdge;
                    for (int c = 0; c < 4; ++c) {
                        mean[c] += p[c];
                        if (onEdge) edge[c] += p[c];
                    }
                }
            for (int c = 0; c < 4; ++c) {
                mean[c] /= static_cast<double>(pixels);
                edge[c] /= static_cast<double>((std::max)(edgePixels, std::size_t{1}));
            }
            constexpr double OpaqueAlpha = 250, FadedEdge = 0.5, Faint = 4;
            if (mean[3] < OpaqueAlpha) return;
            int channel = known;
            for (int c = 0; c < 3 && known < 0; ++c)
                if (mean[c] > Faint && edge[c] < FadedEdge * mean[c] && (channel < 0 || mean[c] > mean[channel])) channel = c;
            for (std::size_t i = 0; i < pixels; ++i) {
                std::uint8_t* p = &level.rgba[i * 4];
                p[3] = channel >= 0 ? p[channel] : (std::max)({p[0], p[1], p[2]});
            }
        }

        // One size for every image, so that they share one array on the GPU. The mask's channel, when known, else -1.
        Image Square(const Image& decoded, int channel) {
            Image square;
            if (decoded.mips.empty()) return square;
            const Mip& source = decoded.mips.front();
            Mip level{ImageSize, ImageSize, std::vector<std::uint8_t>(ImageSize * ImageSize * 4)};
            for (unsigned y = 0; y < ImageSize; ++y)
                for (unsigned x = 0; x < ImageSize; ++x) {
                    const unsigned sx = (std::min)(source.width - 1, x * source.width / ImageSize), sy = (std::min)(source.height - 1, y * source.height / ImageSize);
                    std::memcpy(&level.rgba[(y * ImageSize + x) * 4], &source.rgba[(sy * source.width + sx) * 4], 4);
                }
            MaskIntoAlpha(level, channel);
            square.mips.push_back(std::move(level));
            while (square.mips.back().width > 1) {
                const Mip& above = square.mips.back();
                Mip below{above.width / 2, above.height / 2, std::vector<std::uint8_t>(above.width / 2 * above.height / 2 * 4)};
                for (unsigned y = 0; y < below.height; ++y)
                    for (unsigned x = 0; x < below.width; ++x)
                        for (int c = 0; c < 4; ++c) {
                            const auto at = [&](unsigned ax, unsigned ay) { return above.rgba[(ay * above.width + ax) * 4 + c]; };
                            below.rgba[(y * below.width + x) * 4 + c] = static_cast<std::uint8_t>((at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1) + 2) / 4);
                        }
                square.mips.push_back(std::move(below));
            }
            return square;
        }

        // The exported mesh is in metres with the game's y and z swapped, as the map is.
        Mesh BakeMesh(std::vector<std::uint8_t> bytes, std::vector<Image>& images) {
            constexpr int ComponentUnsignedShort = 5123;
            constexpr float UnitsPerMetre = 100;
            const Glb::File glb = Glb::Open(std::move(bytes));
            const auto& root = glb.root;
            Mesh mesh;
            std::vector<Image> own;
            Glb::MaterialImages decoded(glb, own);
            for (const auto& gltfMesh : root.at("meshes"))
                for (const auto& primitive : gltfMesh.at("primitives")) {
                    const auto& attributes = primitive.at("attributes");
                    const auto positions = glb.Accessor(attributes.at("POSITION").get<int>(), 12);
                    const auto normals = attributes.contains("NORMAL") ? glb.Accessor(attributes.at("NORMAL").get<int>(), 12) : Glb::Slice{};
                    const auto uvs = attributes.contains("TEXCOORD_0") ? glb.Accessor(attributes.at("TEXCOORD_0").get<int>(), 8) : Glb::Slice{};
                    if (mesh.image < 0)
                        if (const int image = decoded.Of(primitive.value("material", -1)); image >= 0) {
                            mesh.image = static_cast<int>(images.size());
                            images.push_back(Square(own[image], -1));
                        }
                    const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
                    for (std::size_t i = 0; i < positions.count; ++i) {
                        float p[3], n[3] = {0, 1, 0};
                        std::memcpy(p, positions.data + i * positions.stride, 12);
                        if (i < normals.count) std::memcpy(n, normals.data + i * normals.stride, 12);
                        MapScene::Vertex vertex{};
                        vertex.position[0] = p[0] * UnitsPerMetre;
                        vertex.position[1] = p[2] * UnitsPerMetre;
                        vertex.position[2] = p[1] * UnitsPerMetre;
                        const float turned[3] = {n[0], n[2], n[1]};
                        for (int axis = 0; axis < 3; ++axis)
                            vertex.normal[axis] = static_cast<std::int8_t>(std::lround(std::clamp(turned[axis], -1.0f, 1.0f) * 127));
                        if (i < uvs.count) std::memcpy(vertex.uv, uvs.data + i * uvs.stride, 8);
                        mesh.radius = (std::max)(mesh.radius, std::sqrt(vertex.position[0] * vertex.position[0] + vertex.position[1] * vertex.position[1] + vertex.position[2] * vertex.position[2]));
                        mesh.vertices.push_back(vertex);
                    }
                    const int indexAccessor = primitive.at("indices").get<int>();
                    const std::size_t indexSize = root.at("accessors").at(indexAccessor).at("componentType").get<int>() == ComponentUnsignedShort ? 2 : 4;
                    const auto indices = glb.Accessor(indexAccessor, indexSize);
                    Mesh::Section section;
                    section.first = static_cast<std::uint32_t>(mesh.indices.size());
                    section.count = static_cast<std::uint32_t>(indices.count);
                    const int materialIndex = primitive.value("material", -1);
                    if (materialIndex >= 0 && root.contains("materials") && static_cast<std::size_t>(materialIndex) < root.at("materials").size()) section.material = Lower(root.at("materials").at(static_cast<std::size_t>(materialIndex)).value("name", std::string()));
                    mesh.sections.push_back(std::move(section));
                    for (std::size_t i = 0; i < indices.count; ++i) {
                        std::uint32_t value = 0;
                        std::memcpy(&value, indices.data + i * indices.stride, indexSize);
                        if (value >= positions.count) throw std::runtime_error("index");
                        mesh.indices.push_back(first + value);
                    }
                }
            return mesh;
        }

        Blend BlendOf(const std::string& mode) {
            if (mode == "blend_additive") return Blend::Additive;
            if (mode == "blend_masked") return Blend::Masked;
            if (mode == "blend_translucent" || mode == "blend_modulate" || mode == "blend_alphacomposite") return Blend::Translucent;
            return Blend::Opaque;
        }

        // The behind-wall copies show only through walls, and the others have no colour to draw.
        bool Unseen(const std::string& material) {
            return Has(material, "behindwall") || Has(material, "behind_wall") || Has(material, "refract") || Has(material, "invisible");
        }

        // One that bends what is behind it, as a shield's surface. The colour it adds to that is in the game's shader alone:
        // drawn plainly it is a solid shell.
        bool Bends(const std::string& material) {
            return Has(material, "distortion");
        }

        // The images the plain drawing takes: those of the emitters the game's shaders don't draw, as EffectsGpu chooses.
        std::vector<bool> PlainImages(const System& system) {
            std::vector<bool> plain(system.images.size());
            const auto mark = [&plain](int image) {
                if (image >= 0 && static_cast<std::size_t>(image) < plain.size()) plain[static_cast<std::size_t>(image)] = true;
            };

            for (const Emitter& emitter : system.emitters) {
                const bool hasMaterial = emitter.material >= 0 && static_cast<std::size_t>(emitter.material) < system.materials.size();
                const Material* material = hasMaterial ? &system.materials[static_cast<std::size_t>(emitter.material)] : nullptr;
                const bool described = material && material->described;
                if (emitter.kind != Kind::Mesh) {
                    if (described && ShadingOf(system, emitter.material, emitter.factory) < 0) mark(material->image);
                    continue;
                }
                const bool game = std::ranges::any_of(emitter.sectionMaterials, [&system](int each) { return ShadingOf(system, each, EffectLook::Factory::Mesh) >= 0; });
                if (game || emitter.mesh < 0 || static_cast<std::size_t>(emitter.mesh) >= system.meshes.size()) continue;
                const int meshImage = system.meshes[static_cast<std::size_t>(emitter.mesh)].image;
                mark(described && material->image >= 0 ? material->image : meshImage);
            }
            return plain;
        }

        struct Parser {
            const Files& files;
            System& system;
            IWICImagingFactory* factory;
            std::map<std::string, int> materials, meshes;
            std::map<std::size_t, int> images; // By payload.
            struct Undecoded {
                std::size_t payload;
                int image;
                int channel;
            };

            std::vector<Undecoded> undecoded;
            // Where an emitter starts on another's particles, by its place in the system and that of the start among its own.
            struct StartsOn {
                std::size_t emitter;
                std::size_t start;
                std::string other;
            };

            std::vector<StartsOn> startsOnOthers;
            std::vector<std::pair<std::size_t, std::string>> followers; // The places of those with a leader, and its name.
            // Every emitter's place by its name, the first's of each, or -1 for one that makes no particles.
            std::map<std::string, int> byName;
            std::vector<std::string> meshMaterials; // The emitter being read's, while its modules are.
            std::map<std::string, int> events;      // An event's number by its name, from 1.

            int EventNamed(const std::string& name) {
                return events.try_emplace(name, static_cast<int>(events.size()) + 1).first->second;
            }

            std::optional<Fed> FedIn(const Json& properties, std::string_view name) const {
                const auto fed = files.fed.find(TextValue(Field(Members(Field(properties, name)), "distribution")));
                return fed != files.fed.end() ? std::optional(fed->second) : std::nullopt;
            }

            // A colour fed by a particle parameter takes it only where the caller set it, as Seris's weapon sets her heal
            // beam's DistanceFade: those the game fades at run time and is never given here (cloaks) would go dark.
            Curve CurveIn(const Json& properties, std::string_view name) const {
                const Json* value = Field(properties, name);
                const bool given = files.givenParameters.contains(TextValue(Field(Members(value), "distribution")));
                return given ? ParameterCurve(value) : OwnCurve(value);
            }

            Curve OwnCurve(const Json* value) const {
                const auto unbaked = files.unbaked.find(TextValue(Field(Members(value), "distribution")));
                return unbaked != files.unbaked.end() ? unbaked->second : CurveOf(value);
            }

            // A size fed by a particle parameter has no baked table and takes its constant, as the game does with a parameter
            // it never sets; ice storms, domes and blasts scale their meshes by an area's radius this way.
            Curve SizeCurveIn(const Json& properties, std::string_view name) const {
                return ParameterCurve(Field(properties, name));
            }

            Curve ParameterCurve(const Json* value) const {
                Curve curve = OwnCurve(value);
                if (curve.Present()) return curve;
                const auto constant = files.parameters.find(TextValue(Field(Members(value), "distribution")));
                if (constant == files.parameters.end()) return curve;
                curve.values = constant->second;
                curve.width = static_cast<std::uint8_t>(constant->second.size());
                return curve;
            }

            // Its place among the system's images, for KeepDrawnImages to fill.
            int ImageOfPayload(std::size_t payload, int channel) {
                if (payload >= files.payloads.size()) return -1;
                const auto [known, added] = images.try_emplace(payload, static_cast<int>(system.images.size()));
                if (added) {
                    system.images.emplace_back();
                    undecoded.push_back({payload, known->second, channel});
                }
                return known->second;
            }

            // Once the system has its look: the game's shaders draw nearly every emitter, and the images of those would take
            // four fifths of an effect's memory for nothing.
            void KeepDrawnImages() {
                const std::vector<bool> drawn = PlainImages(system);
                for (std::size_t i = 0; i < drawn.size(); ++i)
                    if (!drawn[i]) system.images[i] = {};
                for (const Undecoded& each : undecoded) {
                    if (!drawn[static_cast<std::size_t>(each.image)]) continue;
                    const auto& bytes = files.payloads[each.payload];
                    system.images[static_cast<std::size_t>(each.image)] = Square(DecodeImage(factory, bytes.data(), bytes.size()), each.channel);
                }
            }

            int MaterialOf(const std::string& name) {
                if (const auto known = materials.find(name); known != materials.end()) return known->second;
                int index = -1;
                const Json& all = Child(files.system, "materials");
                const auto found = all.is_object() ? all.find(name) : all.end();
                if (name.empty() || name == "none" || Unseen(name)) {
                    // Nothing to draw.
                } else if (found == all.end() || !found->is_object()) {
                    // The tool leaves out some materials a mesh's sections name; the game's shaders may still have them.
                    Material material;
                    material.name = name;
                    index = static_cast<int>(system.materials.size());
                    system.materials.push_back(material);
                } else {
                    Material material;
                    material.name = name;
                    material.described = !Bends(name);
                    const auto blend = found->find("blendMode");
                    material.blendName = blend != found->end() && blend->is_string() ? Lower(blend->get<std::string>()) : std::string();
                    material.blend = BlendOf(material.blendName);
                    const auto texture = found->find("texture");
                    material.mirrored = texture != found->end() && texture->is_string() && Has(Lower(texture->get<std::string>()), "mirror");
                    // The game's sphere packs hold a hard disc in red, a softer one in green and the softest in blue, and their
                    // instances say which in their names.
                    const int channel = !material.mirrored ? -1 : Has(name, "soft") ? 2 : Has(name, "med") ? 1 : 0;
                    if (const auto png = found->find("png"); png != found->end() && png->is_object() && png->contains("$bin")) material.image = ImageOfPayload(png->at("$bin").get<std::size_t>(), channel);
                    if (const auto tint = files.tints.find(name); tint != files.tints.end()) material.tint = tint->second;
                    index = static_cast<int>(system.materials.size());
                    system.materials.push_back(material);
                }
                materials.emplace(name, index);
                return index;
            }

            // The mesh as its emitter turns it before anything else (the type data's Pitch, Yaw and Roll, in degrees), so
            // sizes and rotations apply to it as turned: Azaan's wind tunnel, modelled upright, trails behind the hammer.
            int MeshOf(const std::string& name, Vec3 degrees) {
                const std::string key = name + '|' + std::to_string(degrees.x) + '|' + std::to_string(degrees.y) + '|' + std::to_string(degrees.z);
                if (const auto known = meshes.find(key); known != meshes.end()) return known->second;
                int index = -1;
                if (const auto bytes = files.meshes.find(name); bytes != files.meshes.end()) {
                    try {
                        Mesh mesh = BakeMesh(bytes->second, system.images);
                        if (degrees != Vec3{}) {
                            const Turn turn({degrees.z / 360, degrees.x / 360, degrees.y / 360});
                            for (auto& vertex : mesh.vertices) {
                                const Vec3 at = turn({vertex.position[0], vertex.position[1], vertex.position[2]});
                                const Vec3 normal = turn({static_cast<float>(vertex.normal[0]), static_cast<float>(vertex.normal[1]), static_cast<float>(vertex.normal[2])});
                                const float places[3] = {at.x, at.y, at.z}, normals[3] = {normal.x, normal.y, normal.z};
                                for (int axis = 0; axis < 3; ++axis) {
                                    vertex.position[axis] = places[axis];
                                    vertex.normal[axis] = static_cast<std::int8_t>(std::lround(std::clamp(normals[axis], -127.0f, 127.0f)));
                                }
                            }
                        }
                        if (!mesh.indices.empty()) {
                            index = static_cast<int>(system.meshes.size());
                            system.meshes.push_back(std::move(mesh));
                        }
                    } catch (const std::exception&) {
                    }
                }
                meshes.emplace(key, index);
                return index;
            }

            Emitter::Shape ShapeIn(const Json& p) const {
                Emitter::Shape shape;
                shape.startLocation = CurveIn(p, "startlocation");
                shape.velocityScale = CurveIn(p, "velocityscale");
                shape.positive = {Flag(Field(p, "positive_x"), true), Flag(Field(p, "positive_y"), true), Flag(Field(p, "positive_z"), true)};
                shape.negative = {Flag(Field(p, "negative_x"), true), Flag(Field(p, "negative_y"), true), Flag(Field(p, "negative_z"), true)};
                shape.surfaceOnly = Flag(Field(p, "surfaceonly"), false);
                shape.velocity = Flag(Field(p, "velocity"), false);
                return shape;
            }

            void Module(Emitter& emitter, const Json& module) {
                // A seeded module is its plain one with a fixed random seed, which playing back by index stands in for.
                std::string kind = Lower(module.value("class", std::string()));
                if (constexpr std::string_view Seeded = "_seeded"; kind.ends_with(Seeded)) kind.resize(kind.size() - Seeded.size());
                const Json& p = Properties(module);
                if (!Flag(Field(p, "benabled"), true)) return;
                if (kind == "particlemodulelifetime") {
                    // One fed at run time without a constant lives a second.
                    Curve lifetime = SizeCurveIn(p, "lifetime");
                    emitter.lifetimes.push_back(lifetime.Present() ? std::move(lifetime) : Curve{{1}, 1, 1});
                } else if (kind == "particlemodulesize") {
                    emitter.startSizes.push_back(SizeCurveIn(p, "startsize"));
                } else if (kind == "particlemodulesizemultiplylife") {
                    Step step{Step::What::SizeMultiplyLife, SizeCurveIn(p, "lifemultiplier"), {}, {Flag(Field(p, "multiplyx"), true), Flag(Field(p, "multiplyy"), true), Flag(Field(p, "multiplyz"), true)}};
                    if (step.value.Present()) emitter.steps.push_back(std::move(step));
                } else if (kind == "particlemodulesizemultiplyvelocity") {
                    Step step{Step::What::SizeMultiplyVelocity, CurveIn(p, "velocitymultiplier"), {}, {Flag(Field(p, "multiplyx"), true), Flag(Field(p, "multiplyy"), true), Flag(Field(p, "multiplyz"), true)}};
                    step.lowest = ColorOf(Field(p, "capminsize")).value_or(Tint{});
                    step.highest = ColorOf(Field(p, "capmaxsize")).value_or(Tint{});
                    if (step.value.Present()) emitter.steps.push_back(std::move(step));
                } else if (kind == "particlemodulesizescale") {
                    Step step{Step::What::SizeScale, SizeCurveIn(p, "sizescale"), {}, {Flag(Field(p, "enablex"), true), Flag(Field(p, "enabley"), true), Flag(Field(p, "enablez"), true)}};
                    if (step.value.Present()) emitter.steps.push_back(std::move(step));
                } else if (kind == "particlemodulesizescalebytime") {
                    Step step{Step::What::SizeScaleByTime, SizeCurveIn(p, "sizescalebytime"), {}, {Flag(Field(p, "benablex"), true), Flag(Field(p, "benabley"), true), Flag(Field(p, "benablez"), true)}};
                    if (step.value.Present()) emitter.steps.push_back(std::move(step));
                } else if (kind == "particlemodulecolor") {
                    emitter.startColor = CurveIn(p, "startcolor");
                    emitter.startAlpha = CurveIn(p, "startalpha");
                } else if (kind == "particlemodulecoloroverlife") {
                    emitter.steps.push_back({.what = Step::What::ColorOverLife, .value = CurveIn(p, "coloroverlife"), .alpha = CurveIn(p, "alphaoverlife"), .alphaFed = FedIn(p, "alphaoverlife")});
                } else if (kind == "particlemodulecolorscaleoverlife") {
                    emitter.steps.push_back({.what = Step::What::ColorScaleOverLife, .value = CurveIn(p, "colorscaleoverlife"), .alpha = CurveIn(p, "alphascaleoverlife"), .alphaFed = FedIn(p, "alphascaleoverlife")});
                } else if (kind == "particlemodulevelocity") {
                    emitter.starts.push_back(Emitter::Velocity{CurveIn(p, "startvelocity"), CurveIn(p, "startvelocityradial"), Flag(Field(p, "binworldspace"), false)});
                } else if (kind == "particlemodulevelocitycone") {
                    const Tint about = ColorOf(Field(p, "direction")).value_or(Tint{0, 0, 1});
                    const Vec3 along{about[0], about[1], about[2]};
                    emitter.starts.push_back(Emitter::VelocityCone{CurveIn(p, "velocity"), CurveIn(p, "angle"), along * (1 / (std::max)(Length(along), 1e-4f))});
                } else if (kind == "particlemodulevelocityoverlifetime") {
                    MultiplyBy(emitter.velocityLife, CurveIn(p, "veloverlife"));
                    emitter.velocityLifeInWorld = Flag(Field(p, "binworldspace"), false);
                } else if (kind == "particlemodulevelocityinheritparent") {
                    emitter.starts.push_back(Emitter::ParentVelocity{CurveIn(p, "scale")});
                } else if (kind == "particlemoduleacceleration") {
                    emitter.accelerations.push_back({CurveIn(p, "acceleration"), Flag(Field(p, "balwaysinworldspace"), false)});
                } else if (kind == "particlemoduleaccelerationoverlifetime") {
                    emitter.accelerationLife = CurveIn(p, "acceloverlife");
                    emitter.accelerationLifeInWorld = Flag(Field(p, "balwaysinworldspace"), false);
                } else if (kind == "particlemodulelocation" || kind == "particlemodulelocationworldoffset") {
                    emitter.starts.push_back(Emitter::Location{CurveIn(p, "startlocation"), kind.ends_with("worldoffset")});
                } else if (kind == "particlemodulelocationemitter") {
                    Emitter::OnOther on;
                    on.inTurn = Has(TextValue(Field(p, "selectionmethod")), "sequential");
                    if (Flag(Field(p, "binheritsourcevelocity"), false)) on.velocityShare = Number(Field(p, "inheritsourcevelocityscale"), 1);
                    startsOnOthers.push_back({system.emitters.size(), emitter.starts.size(), TextValue(Field(p, "emittername"))});
                    emitter.starts.push_back(on);
                } else if (kind == "particlemodulelocationemitterdirect") {
                    followers.emplace_back(system.emitters.size(), TextValue(Field(p, "emittername")));
                } else if (kind == "particlemoduleattractorpoint") {
                    // One that leaves the speed a particle keeps alone gives it a push that is gone by the next frame.
                    if (Flag(Field(p, "baffectbasevelocity"), false)) emitter.attractors.push_back({CurveIn(p, "position"), CurveIn(p, "range"), CurveIn(p, "strength"), Flag(Field(p, "strengthbydistance"), true), Flag(Field(p, "buseworldspaceposition"), false)});
                } else if (kind == "particlemodulelocationprimitivesphere") {
                    emitter.starts.push_back(Emitter::Sphere{SizeCurveIn(p, "startradius"), ShapeIn(p)});
                } else if (kind == "particlemodulelocationprimitivecylinder") {
                    Emitter::Cylinder cylinder{SizeCurveIn(p, "startradius"), SizeCurveIn(p, "startheight"), ShapeIn(p)};
                    const std::string axis = TextValue(Field(p, "heightaxis"));
                    cylinder.axis = Has(axis, "_x") ? 0 : Has(axis, "_y") ? 1 : 2;
                    cylinder.acrossOnly = Flag(Field(p, "radialvelocity"), true);
                    cylinder.turnsMiddle = Flag(Field(p, "badjustforworldspace"), false);
                    emitter.starts.push_back(std::move(cylinder));
                } else if (kind == "particlemodulerotation") {
                    emitter.startRotations.push_back(CurveIn(p, "startrotation"));
                } else if (kind == "particlemodulecameraoffset") {
                    emitter.cameraOffset = CurveIn(p, "cameraoffset");
                    emitter.cameraOffsetStays = Flag(Field(p, "bspawntimeonly"), false);
                } else if (kind == "particlemodulerotationrate") {
                    emitter.rotationRates.push_back(CurveIn(p, "startrotationrate"));
                } else if (kind == "particlemodulerotationratemultiplylife") {
                    MultiplyBy(emitter.rotationRateLife, CurveIn(p, "lifemultiplier"));
                } else if (kind == "particlemodulemeshrotation") {
                    emitter.meshRotations.push_back(CurveIn(p, "startrotation"));
                } else if (kind == "particlemodulemeshrotationrate") {
                    emitter.meshRotationRates.push_back(CurveIn(p, "startrotationrate"));
                } else if (kind == "particlemodulemeshrotationratemultiplylife") {
                    MultiplyBy(emitter.meshRotationRateLife, CurveIn(p, "lifemultiplier"));
                } else if (kind == "particlemodulemeshrotationrateoverlife") {
                    emitter.meshRotationRateAdded = CurveIn(p, "rotrate");
                } else if (kind == "particlemodulebeamsource") {
                    emitter.beamSource.at = CurveIn(p, "source");
                    emitter.beamSource.stays = Flag(Field(p, "blocksource"), false);
                    // The other methods go along the emitter's axis, whatever the tangent says.
                    if (Has(TextValue(Field(p, "sourcetangentmethod")), "userset")) emitter.beamSource.tangent = CurveIn(p, "sourcetangent");
                    emitter.beamSource.strength = CurveIn(p, "sourcestrength");
                } else if (kind == "particlemodulebeamtarget") {
                    emitter.beamTarget.at = CurveIn(p, "target");
                    emitter.beamTarget.stays = Flag(Field(p, "blocktarget"), false);
                    if (Has(TextValue(Field(p, "targettangentmethod")), "userset")) emitter.beamTarget.tangent = CurveIn(p, "targettangent");
                    emitter.beamTarget.strength = CurveIn(p, "targetstrength");
                    // A point in the world only makes sense as one the game sets for each effect, by the parameter that feeds it
                    // or the actor it names.
                    emitter.reaches = Flag(Field(p, "btargetabsolute"), false) ? Emitter::Reaches::Given : Emitter::Reaches::Own;
                } else if (kind == "particlemodulebeammodifier") {
                    const bool target = Has(TextValue(Field(p, "modifiertype")), "target");
                    if (Flag(Field(Members(Field(p, "positionoptions")), "bmodify"), false)) (target ? emitter.beamTarget : emitter.beamSource).added = CurveIn(p, "position");
                } else if (kind == "particlemodulebeamnoise") {
                    if (!Flag(Field(p, "blowfreq_enabled"), false)) return;
                    auto& noise = emitter.noise;
                    noise.points = std::clamp(static_cast<int>(Number(Field(p, "frequency"), 0)), 0, MostBeamPieces);
                    const int fewest = static_cast<int>(Number(Field(p, "frequency_lowrange"), 0));
                    noise.fewest = fewest > 0 ? (std::min)(fewest, noise.points) : noise.points;
                    noise.range = CurveIn(p, "noiserange");
                    noise.rangeScale = CurveIn(p, "noiserangescale");
                    noise.lasts = (std::max)(Number(Field(p, "noiselocktime"), 0), 0.0f);
                    noise.each = Number(Field(p, "frequencydistance"), 0);
                    if (Flag(Field(p, "bapplynoisescale"), false)) noise.shortScale = CurveIn(p, "noisescale");
                } else if (kind == "particlemodulesubuv") {
                    emitter.subImage = CurveIn(p, "subimageindex");
                } else if (kind == "particlemodulesubuvmovie") {
                    // A starting frame of 0 is any frame, 1 the first, and one above that itself (the engine's reading).
                    emitter.movieRate = CurveIn(p, "framerate");
                    const int start = static_cast<int>(Number(Field(p, "startingframe"), 1));
                    emitter.movieStart = start == 0 ? -1 : start == 1 ? 0 : start;
                } else if (kind == "particlemodulesubuvdirect") {
                    // Counted in sub-images; those of the game hold still, and span one of them or nothing.
                    const Vec3 first = VectorAt(CurveIn(p, "subuvposition"), 0, {});
                    emitter.onlyFrame = static_cast<int>(first.y) * emitter.framesX + static_cast<int>(first.x);
                    emitter.onlyFramesCorner = VectorAt(CurveIn(p, "subuvsize"), 0, {}).x == 0;
                } else if (kind == "particlemodulelocationdirect") {
                    emitter.directLocation = CurveIn(p, "location");
                    emitter.directOffset = CurveIn(p, "locationoffset");
                } else if (kind == "particlemodulelocationbonesocket") {
                    // Every one in use names a single socket and keeps its particles there.
                    for (const auto& source : Members(Field(p, "sourcelocations"))) {
                        const Json& members = Members(&source);
                        const Tint beside = ColorOf(Field(members, "offset")).value_or(Tint{});
                        system.onActor = System::OnActor{TextValue(Field(members, "bonesocketname")), {beside[0], beside[1], beside[2]}};
                        emitter.onSocket = true;
                    }
                } else if (kind == "particlemoduleeventgenerator") {
                    for (const auto& event : Members(Field(p, "events"))) {
                        const Json& members = Members(&event);
                        if (const auto moment = MomentOf(TextValue(Field(members, "type")))) emitter.raises.push_back({EventNamed(TextValue(Field(members, "customname"))), *moment});
                    }
                } else if (kind == "particlemoduleeventreceiverspawn") {
                    // One that names no type answers all.
                    const auto type = MomentOf(TextValue(Field(p, "eventgeneratortype")));
                    const Curve velocityShare = Flag(Field(p, "binheritvelocity"), false) ? CurveIn(p, "inheritvelocityscale") : Curve{};
                    for (const auto moment : {Emitter::Moment::Birth, Emitter::Moment::Death, Emitter::Moment::Contact})
                        if (!type || *type == moment) emitter.answers.push_back({EventNamed(TextValue(Field(p, "eventname"))), moment, CurveIn(p, "spawncount"), velocityShare});
                } else if (kind == "particlemodulecollision") {
                    // Unwritten values are the class's defaults (Engine.upk's Default__ParticleModuleCollision).
                    using Last = Emitter::Collision::Last;
                    const std::string completion = TextValue(Field(p, "collisioncompletionoption"));
                    if (!Flag(Field(p, "bcollidewithworld"), true) || emitter.kind == Kind::Beam) return;
                    auto& collision = emitter.collision;
                    collision.on = true;
                    collision.floorsCount = Flag(Field(p, "bonlyverticalnormalsdecrementcount"), false);
                    collision.last = completion.empty() || Has(completion, "kill") ? Last::Ends : Has(completion, "halt") ? Last::LetsThrough : Last::Holds;
                    collision.ahead = 1 / Number(Field(p, "dirscalar"), 3.5f);
                    collision.delay = FloatAt(CurveIn(p, "delayamount"), 0, 0);
                    collision.within = Number(Field(p, "maxcollisiondistance"), 1000);
                    collision.times = CurveIn(p, "maxcollisions");
                    collision.keeps = CurveIn(p, "dampingfactor");
                    collision.sizedBy = static_cast<std::uint32_t>(emitter.steps.size());
                } else if (kind == "particlemoduleorbit") {
                    const auto part = [&](const char* amount, const char* options) {
                        const Json& when = Members(Field(p, options));
                        Emitter::Orbit::Part read{CurveIn(p, amount), Flag(Field(when, "bprocessduringspawn"), true), false, Flag(Field(when, "buseemittertime"), false)};
                        read.overLife = read.value.Present() && Flag(Field(when, "bprocessduringupdate"), false);
                        return read;
                    };
                    emitter.orbits.push_back({part("offsetamount", "offsetoptions"), part("rotationamount", "rotationoptions"), part("rotationrateamount", "rotationrateoptions")});
                } else if (kind == "particlemodulekillbox") {
                    using In = Emitter::Bound::In;
                    const In in = Flag(Field(p, "babsolute"), false) ? In::World : emitter.localSpace || Flag(Field(p, "baxisalignedandfixedsize"), true) ? In::AboutEffect : In::Effect;
                    emitter.bounds.push_back({VectorAt(CurveIn(p, "lowerleftcorner"), 0, {}), VectorAt(CurveIn(p, "upperrightcorner"), 0, {}), in, Flag(Field(p, "bkillinside"), false)});
                } else if (kind == "particlemodulekillheight") {
                    // Every one in the game ends what falls below a height.
                    emitter.bounds.push_back({{-Never, -Never, FloatAt(CurveIn(p, "height"), 0, 0)}, {Never, Never, Never}});
                } else if (kind == "particlemoduleorientationaxislock") {
                    const std::string lock = TextValue(Field(p, "lockaxisflags"));
                    if (lock.empty() || Has(lock, "none")) return;
                    const float sign = Has(lock, "negative") ? -1.0f : 1.0f;
                    if (Has(lock, "rotate")) {
                        emitter.facing = Facing::LockedRoll;
                        emitter.lockUp = Has(lock, "_x") ? Vec3{1, 0, 0} : Has(lock, "_y") ? Vec3{0, 1, 0} : Vec3{};
                        emitter.lockRight = Has(lock, "_z") ? Vec3{0, 0, -1} : Vec3{};
                        return;
                    }
                    emitter.facing = Facing::LockedFacing;
                    emitter.lockUp = Has(lock, "_z") ? Vec3{1, 0, 0} : Vec3{0, 0, 1};
                    emitter.lockRight = Has(lock, "_y") ? Vec3{-sign, 0, 0} : Vec3{0, Has(lock, "_z") ? -sign : sign, 0};
                } else if (kind == "particlemodulespawnperunit") {
                    const float unit = Number(Field(p, "unitscalar"), 50);
                    const Curve perUnit = CurveIn(p, "spawnperunit");
                    const float share = FloatAt(perUnit, 0, 0);
                    // A share below one a unit still comes to one: a particle takes only a single unit off the way the engine
                    // has saved up for it.
                    emitter.perUnit = unit > 0 && share > 0 ? (std::max)(share, 1.0f) / unit : 0;
                    // One that dies away over the loop, as the dust of a dodge roll, soon asks for more way each time than is
                    // gone by then.
                    constexpr float TooLittle = 0.2f;
                    emitter.perUnitUntil = StaysBelow(perUnit, TooLittle);
                    // The engine's distances are a frame's. A slow one here for a jump, which a recording spreads over some.
                    constexpr float JumpFrame = 1.0f / 60;
                    emitter.ownRateOnlyStill = Flag(Field(p, "bignorespawnratewhenmoving"), false);
                    emitter.ownRate = emitter.ownRateOnlyStill || Flag(Field(p, "bprocessspawnrate"), true);
                    emitter.movingSpeed = Number(Field(p, "movementtolerance"), 0.1f) * unit / GameFrame;
                    // Not asked of a ribbon (FParticleRibbonEmitterInstance::GetSpawnPerUnitAmount), as Zhin's sword trails.
                    emitter.leastSpeed = emitter.kind == Kind::Ribbon ? 0 : Number(Field(p, "minframedistance"), 0) / GameFrame;
                    emitter.jumpSpeed = Number(Field(p, "maxframedistance"), 0) / JumpFrame;
                    if (!Flag(Field(p, "bprocessburstlist"), true)) emitter.bursts.clear();
                } else if (kind == "particlemodulemeshmaterial") {
                    meshMaterials.clear();
                    for (const auto& each : Members(Field(p, "meshmaterials")))
                        meshMaterials.push_back(TextValue(&each));
                } else if (kind == "particlemoduleparameterdynamic") {
                    // The engine's beams carry no dynamic parameters, so their materials get ones: taken here, Kinessa's
                    // scoped trail (trailfade -3 while bright) was never visible to her.
                    if (emitter.kind == Kind::Beam) return;
                    emitter.dynamic = true;
                    const Json& list = Members(Field(p, "dynamicparams"));
                    for (std::size_t i = 0; i < list.size() && i < emitter.dynamicParameters.size(); ++i) {
                        const Json& members = Members(&list[i]);
                        DynamicParameter& parameter = emitter.dynamicParameters[i];
                        parameter.value = CurveIn(members, "paramvalue");
                        parameter.emitterTime = Flag(Field(members, "buseemittertime"), false);
                        parameter.spawnOnly = Flag(Field(members, "bspawntimeonly"), false);
                        parameter.scaleVelocity = Flag(Field(members, "bscalevelocitybyparamvalue"), false);
                        const std::string method = TextValue(Field(members, "valuemethod"));
                        using From = DynamicParameter::From;
                        parameter.from = Has(method, "velocityx") ? From::VelocityX : Has(method, "velocityy") ? From::VelocityY : Has(method, "velocityz") ? From::VelocityZ : Has(method, "velocitymag") ? From::Speed : From::Value;
                    }
                }
            }

            // The type data of a mesh emitter says what turns its meshes before its alignment does, and that before its modules.
            static Emitter::MeshTurn MeshTurnOf(const Json& data, bool alongWay, bool hasModules) {
                using By = Emitter::MeshTurn::By;
                Emitter::MeshTurn turn;
                turn.by = alongWay ? By::Way : hasModules ? By::Modules : By::Rotation;
                const std::string lock = TextValue(Field(data, "axislockoption"));
                if (!lock.empty() && !Has(lock, "none") && !Has(lock, "rotate")) {
                    const float sign = Has(lock, "negative") ? -1.0f : 1.0f;
                    turn.axis = Has(lock, "_x") ? Vec3{sign, 0, 0} : Has(lock, "_y") ? Vec3{0, sign, 0} : Vec3{0, 0, sign};
                    turn.by = By::Axis;
                }
                if (!Flag(Field(data, "bcamerafacing"), false)) return turn;

                const std::string option = TextValue(Field(data, "camerafacingoption"));
                const float sign = Has(option, "negative") ? -1.0f : 1.0f;
                turn.top = Has(option, "yup") || Has(option, "yaxis") ? Vec3{0, sign, 0} : Vec3{0, 0, sign};
                turn.by = Has(option, "velocity") ? By::WayToEye : Has(option, "lockedaxis") ? By::AxisToEye : option.empty() || Has(option, "noup") ? By::Eye : By::EyeUpright;
                turn.rolls = Flag(Field(data, "bapplyparticlerotationasspin"), false);
                return turn;
            }

            // Each section of an emitter's mesh in the material the engine gives it (FDynamicMeshEmitterData::FLODInfo): the
            // mesh material module's, else `overriding`, else the mesh's own. False where none of it can be drawn.
            bool GiveSectionMaterials(Emitter& emitter, const std::string& overriding) {
                const auto named = [](const std::string& name) { return !name.empty() && name != "none"; };
                const Mesh& mesh = system.meshes[static_cast<std::size_t>(emitter.mesh)];
                bool allUnseen = true;
                for (std::size_t s = 0; s < mesh.sections.size(); ++s) {
                    const std::string& material = s < meshMaterials.size() && named(meshMaterials[s]) ? meshMaterials[s] : named(overriding) ? overriding : mesh.sections[s].material;
                    allUnseen = allUnseen && Unseen(material);
                    emitter.sectionMaterials.push_back(MaterialOf(material));
                    if (emitter.material < 0) emitter.material = emitter.sectionMaterials.back();
                }
                return !allUnseen && (emitter.material >= 0 || mesh.image >= 0);
            }

            void Add(const Json& source) {
                const Json& own = Properties(Child(source, "props"));
                const std::string name = TextValue(Field(own, "emittername"));
                const auto [named, isFirst] = byName.try_emplace(name, -1);
                const auto lods = source.find("lods");
                if (lods == source.end() || !lods->is_array() || lods->empty()) return;
                const Json& lod = lods->at(0);
                const Json& required = Properties(Child(lod, "required"));
                // The engine asks the level alone whether it is on (UParticleSystemComponent::Tick), whatever its modules' own switches say.
                if (!Flag(Field(Properties(Child(lod, "props")), "benabled"), true)) return;
                if (Has(name, "behind")) return;
                Emitter emitter;
                emitter.levels = source.value("levels", emitter.levels);
                emitter.number = source.value("number", emitter.number);
                for (const auto& channel : Members(Field(own, "m_particlechannels"))) {
                    if (!Flag(&channel.at("value"), false)) continue;
                    const std::string which = Lower(channel.value("name", std::string()));
                    if (which == "localowner") emitter.channels |= static_cast<std::uint8_t>(Channel::Owner);
                    if (which == "friendly") emitter.channels |= static_cast<std::uint8_t>(Channel::Friendly);
                    if (which == "enemy") emitter.channels |= static_cast<std::uint8_t>(Channel::Enemy);
                }
                const Json& typeData = Child(lod, "typeData");
                const std::string type = typeData.is_object() ? Lower(typeData.value("class", std::string())) : std::string();
                const Json& data = Properties(typeData);
                if (type == "particlemoduletypedatamesh") {
                    emitter.kind = Kind::Mesh;
                    emitter.mesh = MeshOf(TextValue(Field(data, "mesh")), {Number(Field(data, "pitch"), 0), Number(Field(data, "yaw"), 0), Number(Field(data, "roll"), 0)});
                } else if (type == "particlemoduletypedataribbon") {
                    emitter.kind = Kind::Ribbon;
                    emitter.tileDistance = Number(Field(data, "tilingdistance"), 0);
                    emitter.trailLimit = static_cast<int>(Number(Field(data, "maxparticleintrailcount"), 0));
                    // bDeadTrailsOnDeactivate only keeps a stopped trail from growing: what hangs there stays for its particles' life
                    // (FDynamicRibbonEmitterData::FillVertexData draws dead trails too).
                    emitter.startsWithOne = Flag(Field(data, "bspawninitialparticle"), false);
                    const std::string axis = TextValue(Field(data, "renderaxis"));
                    emitter.spreads = Has(axis, "sourceup") ? Emitter::Spreads::ByEffect : Has(axis, "worldup") ? Emitter::Spreads::Upright : Emitter::Spreads::ToEye;
                } else if (type == "particlemoduletypedatabeam2") {
                    emitter.kind = Kind::Beam;
                    emitter.beamCount = std::clamp(static_cast<int>(Number(Field(data, "maxbeamcount"), 1)), 1, MostBeams);
                    emitter.alwaysOn = Flag(Field(data, "balwayson"), false);
                    emitter.beamAhead = FloatAt(CurveIn(data, "distance"), 0, 25);
                    emitter.beamSpeed = Number(Field(data, "speed"), 10);
                    // The engine's default is no taper, which cooked data leaves out.
                    const std::string taperMethod = TextValue(Field(data, "tapermethod"));
                    emitter.tapers = !taperMethod.empty() && !Has(taperMethod, "none");
                    emitter.taper = CurveIn(data, "taperfactor");
                    emitter.taperScale = CurveIn(data, "taperscale");
                    emitter.beamPieces = std::clamp(static_cast<int>(Number(Field(data, "interpolationpoints"), 0)), 0, MostBeamPieces);
                    constexpr int MostSheets = 8;
                    emitter.sheets = std::clamp(static_cast<int>(Number(Field(data, "sheets"), 1)), 1, MostSheets);
                    emitter.tileDistance = Number(Field(data, "texturetiledistance"), 0);
                } else if (!type.empty()) {
                    return;
                }
                emitter.localSpace = Flag(Field(required, "buselocalspace"), false);
                emitter.killOnDeactivate = Flag(Field(required, "bkillondeactivate"), false);
                const auto rangeOf = [&required](const char* highest, float otherwise, const char* lowest, const char* ranges) {
                    const float high = Number(Field(required, highest), otherwise);
                    const float low = Flag(Field(required, ranges), false) ? Number(Field(required, lowest), 0) : high;
                    return std::minmax({low, high});
                };
                std::tie(emitter.durationLow, emitter.duration) = rangeOf("emitterduration", 1, "emitterdurationlow", "bemitterdurationuserange");
                std::tie(emitter.delayLow, emitter.delay) = rangeOf("emitterdelay", 0, "emitterdelaylow", "bemitterdelayuserange");
                emitter.drawsEachLoop = Flag(Field(required, "bdurationrecalceachloop"), false) && (emitter.durationLow < emitter.duration || emitter.delayLow < emitter.delay);
                emitter.loops = static_cast<int>(Number(Field(required, "emitterloops"), 0));
                emitter.delayFirstLoopOnly = Flag(Field(required, "bdelayfirstlooponly"), false);
                // A distance the emitter leaves alone isn't written: it is the class's default (ParticleModuleRequired's
                // defaultproperties), so culling switched on with none of its own culls at 10 and fades in to 150.
                emitter.nearCull = Number(Field(required, "nearculldistance"), 10);
                emitter.nearFade = Number(Field(required, "nearfadedistance"), 150);
                emitter.farFade = Number(Field(required, "farfadedistance"), 2000);
                emitter.farCull = Number(Field(required, "farculldistance"), 2100);
                emitter.nearCulled = emitter.kind == Kind::Sprite && Flag(Field(required, "benablenearparticleculling"), false);
                emitter.farCulled = emitter.kind == Kind::Sprite && Flag(Field(required, "benablefarparticleculling"), false);
                emitter.trimmed = Flag(Field(required, "benableparticletrimming"), true);
                emitter.framesX = (std::max)(1, static_cast<int>(Number(Field(required, "subimages_horizontal"), 1)));
                emitter.framesY = (std::max)(1, static_cast<int>(Number(Field(required, "subimages_vertical"), 1)));
                emitter.randomFrame = Has(TextValue(Field(required, "interpolationmethod")), "random");
                const std::string alignment = TextValue(Field(required, "screenalignment"));
                emitter.facing = Has(alignment, "velocity") ? Facing::Velocity : Has(alignment, "rectangle") ? Facing::Rectangle : Facing::Camera;
                emitter.rectangle = emitter.facing != Facing::Camera;
                const Json& macro = Flag(Field(required, "boverridesystemmacrouv"), false) ? required : Properties(Child(files.system, "system"));
                if (const auto at = ColorOf(Field(macro, "macrouvposition"))) emitter.macroAt = {(*at)[0], (*at)[1], (*at)[2]};
                emitter.macroRadius = Number(Field(macro, "macrouvradius"), &macro == &required ? 0.0f : 200.0f);
                const std::string order = TextValue(Field(required, "sortmode"));
                using Order = Emitter::Order;
                emitter.order = Has(order, "viewprojdepth") ? Order::Deepest : Has(order, "distancetoview") ? Order::Farthest : Has(order, "oldestfirst") ? Order::MostLived : Has(order, "newestfirst") ? Order::LeastLived : Order::Born;
                const Json& spawn = Properties(Child(lod, "spawn"));
                emitter.rate = CurveIn(spawn, "rate");
                if (!emitter.rate.Present()) emitter.rate = CurveIn(required, "spawnrate");
                emitter.rateScale = CurveIn(spawn, "ratescale");
                // The engine's ribbons take no bursts (FParticleRibbonEmitterInstance::Spawn).
                static const Json none = Json::array();
                for (const auto& burst : emitter.kind != Kind::Ribbon && Flag(Field(spawn, "bprocessburstlist"), true) ? Members(Field(spawn, "burstlist")) : none) {
                    const Json& members = Members(&burst);
                    emitter.bursts.push_back({static_cast<int>(Number(Field(members, "count"), 0)), static_cast<int>(Number(Field(members, "countlow"), -1)), Number(Field(members, "time"), 0)});
                }
                // A duration of zero never loops (ParticleModuleRequired.EmitterDuration), as the one mesh of a rocket or
                // a cannonball: one stretch without end.
                if (emitter.duration <= 0) {
                    emitter.duration = emitter.durationLow = Never;
                    emitter.loops = 1;
                }
                SumChangingRate(emitter);
                meshMaterials.clear();
                for (const auto& module : Child(lod, "modules"))
                    if (module.is_object()) Module(emitter, module);
                // A beam of a set length takes no target.
                if (Has(TextValue(Field(data, "beammethod")), "distance")) emitter.reaches = Emitter::Reaches::Ahead;
                const std::string material = TextValue(Field(required, "material"));
                if (emitter.kind == Kind::Mesh) {
                    emitter.meshTurn = MeshTurnOf(data, Has(alignment, "velocity"), !emitter.meshRotations.empty() || !emitter.meshRotationRates.empty() || emitter.meshRotationRateAdded.Present());
                    emitter.unseen = emitter.mesh < 0 || !GiveSectionMaterials(emitter, Flag(Field(data, "boverridematerial"), false) ? material : std::string());
                } else {
                    emitter.material = MaterialOf(material);
                    emitter.unseen = emitter.material < 0;
                }
                const std::string interpolation = TextValue(Field(required, "interpolationmethod"));
                const bool subImages = emitter.framesX * emitter.framesY > 1 && !interpolation.empty() && !Has(interpolation, "none");
                emitter.blendFrames = subImages && Has(interpolation, "blend");
                // Without an interpolation the engine draws the whole image whatever its sub-image counts say, as Io's
                // muzzle flash (2 by 2): one frame of it showed the middle of its glow in a corner, cut off square.
                if (!subImages) emitter.framesX = emitter.framesY = 1;
                emitter.mirrorsBySides = !subImages && Flag(Field(required, "ballowimageflipping"), false) && !Flag(Field(required, "bsquareimageflipping"), false);
                using EffectLook::Factory;
                if (emitter.kind == Kind::Mesh) {
                    emitter.factory = Factory::Mesh;
                } else if (emitter.kind == Kind::Ribbon || emitter.kind == Kind::Beam) {
                    emitter.factory = emitter.dynamic ? Factory::TrailDynamic : Factory::Trail;
                } else {
                    emitter.factory = subImages ? (emitter.dynamic ? Factory::SubUvDynamic : Factory::SubUv) : (emitter.dynamic ? Factory::SpriteDynamic : Factory::Sprite);
                }
                // The engine's lifetime of zero, or none at all, keeps a particle for as long as its effect runs, as a
                // shield's dome does.
                emitter.endless = MostLifetime(emitter) <= 0;
                if (Flag(Field(required, "busemaxdrawcount"), true)) LimitDrawn(emitter, Number(Field(required, "maxdrawcount"), 500));
                // What only adds its light comes to the same in any order.
                if (emitter.kind == Kind::Sprite && emitter.mostDrawn == 0 && !emitter.unseen && system.materials[static_cast<std::size_t>(emitter.material)].blend == Blend::Additive) emitter.order = Order::Born;
                // A colour a little below zero is still one: a hit's screen flash takes green and blue a tenth under to deepen its red.
                const auto negative = [](const Curve& curve) { return std::any_of(curve.values.begin(), curve.values.end(), [](float value) { return value < -0.25f; }); };
                emitter.colorIsData = negative(emitter.startColor) || std::any_of(emitter.steps.begin(), emitter.steps.end(), [&](const Step& step) { return (step.what == Step::What::ColorOverLife || step.what == Step::What::ColorScaleOverLife) && negative(step.value); });
                emitter.velocityLifeIntegral = LifeIntegral(emitter.velocityLife);
                emitter.rotationLifeIntegral = LifeIntegral(emitter.rotationRateLife);
                emitter.meshRotationLifeIntegral = LifeIntegral(emitter.meshRotationRateLife);
                emitter.meshRotationAddedIntegral = LifeIntegral(emitter.meshRotationRateAdded);
                if (!emitter.accelerations.empty() && emitter.velocityLife.Present()) emitter.accelerationReach = ReachOf({}, emitter.velocityLife);
                emitter.accelerationLifeSpeed = LifeIntegral(emitter.accelerationLife);
                if (emitter.accelerationLife.Present()) emitter.accelerationLifeReach = ReachOf(emitter.accelerationLifeSpeed, emitter.velocityLife);
                system.collides = system.collides || emitter.collision.on;
                if (isFirst) named->second = static_cast<int>(system.emitters.size());
                system.emitters.push_back(std::move(emitter));
            }

            // Once all are read, as one may start on another that comes after it.
            void FindOthers() {
                for (const StartsOn& on : startsOnOthers) {
                    const auto found = byName.find(on.other);
                    if (!on.other.empty() && found != byName.end()) std::get<Emitter::OnOther>(system.emitters[on.emitter].starts[on.start]).emitter = found->second;
                }
                for (const auto& [follower, name] : followers) {
                    const auto found = byName.find(name);
                    if (found == byName.end() || found->second < 0) continue;
                    Emitter& emitter = system.emitters[follower];
                    const Emitter& leader = system.emitters[static_cast<std::size_t>(found->second)];
                    emitter.follows = found->second;
                    emitter.lifetimes = leader.lifetimes;
                    emitter.endless = leader.endless;
                }
            }
        };

        // Calls each(other) with the place of every emitter whose particles one asks about, to start on them or to answer what
        // happens to them.
        template<class Each>
        void EachAsked(const System& system, const Emitter& emitter, Each&& each) {
            const auto atEachLevel = [&](int asked) {
                for (std::size_t other = 0; asked >= 0 && other < system.emitters.size(); ++other)
                    if (system.emitters[other].number == system.emitters[static_cast<std::size_t>(asked)].number) each(other);
            };
            for (const auto& start : emitter.starts)
                if (const auto* on = std::get_if<Emitter::OnOther>(&start)) atEachLevel(on->emitter);
            atEachLevel(emitter.follows);
            for (const Emitter::Answered& answered : emitter.answers)
                for (std::size_t other = 0; other < system.emitters.size(); ++other)
                    if (Raises(system.emitters[other], answered)) each(other);
        }

        // Leaves the emitters that are drawn and those that they ask, in turn.
        void DropUnseen(System& system) {
            std::vector<bool> kept(system.emitters.size());
            const auto keep = [&](const auto& self, std::size_t e) -> void {
                if (kept[e]) return;
                kept[e] = true;
                EachAsked(system, system.emitters[e], [&](std::size_t other) { self(self, other); });
            };
            for (std::size_t e = 0; e < system.emitters.size(); ++e)
                if (!system.emitters[e].unseen) keep(keep, e);

            std::vector<Emitter> left;
            std::vector<int> moved(system.emitters.size(), -1);
            for (std::size_t e = 0; e < system.emitters.size(); ++e) {
                if (!kept[e]) continue;
                moved[e] = static_cast<int>(left.size());
                left.push_back(std::move(system.emitters[e]));
            }
            for (Emitter& emitter : left) {
                for (auto& start : emitter.starts)
                    if (auto* on = std::get_if<Emitter::OnOther>(&start); on && on->emitter >= 0) on->emitter = moved[static_cast<std::size_t>(on->emitter)];
                if (emitter.follows >= 0) emitter.follows = moved[static_cast<std::size_t>(emitter.follows)];
            }
            // Those of one number lie side by side.
            std::uint32_t before = 0, numbers = 0;
            for (Emitter& emitter : left) {
                if (&emitter == left.data() || emitter.number != before) ++numbers;
                before = std::exchange(emitter.number, numbers - 1);
            }
            system.emitters = std::move(left);
        }

        void SetAskedFor(System& system) {
            for (int pass = 0; pass < MostInAChain; ++pass)
                for (const Emitter& emitter : system.emitters)
                    EachAsked(system, emitter, [&](std::size_t other) {
                        float& askedFor = system.emitters[other].askedFor;
                        askedFor = (std::max)(askedFor, LongestLife(emitter) + emitter.askedFor);
                    });
        }

        // The game's shaders for every material, for the vertex factories its emitters draw with. An emitter left with
        // neither those nor the tool's description of its material can't be drawn.
        void ReadLook(const std::string& package, System& system, const std::shared_ptr<const EffectLook::Fetched>& startup, const Limits& limits) {
            std::vector<EffectLook::Wanted> wanted(system.materials.size());
            for (std::size_t m = 0; m < wanted.size(); ++m) {
                wanted[m].material = system.materials[m].name;
                wanted[m].blend = system.materials[m].blendName;
            }
            for (const Emitter& emitter : system.emitters) {
                if (emitter.material >= 0) wanted[static_cast<std::size_t>(emitter.material)].factories |= EffectLook::Bit(emitter.factory);
                for (const int section : emitter.sectionMaterials)
                    if (section >= 0) wanted[static_cast<std::size_t>(section)].factories |= EffectLook::Bit(EffectLook::Factory::Mesh);
            }
            system.look = EffectLook::Read(package, wanted, startup, limits.textures, limits.materialQuality);
            if (system.look)
                for (std::size_t m = 0; m < system.materials.size(); ++m) {
                    const auto& shadings = system.look->materials[m].shadings;
                    if (std::any_of(shadings.begin(), shadings.end(), [](int s) { return s >= 0; })) system.materials[m].look = static_cast<int>(m);
                }
            const auto drawable = [&system](int material) {
                if (material < 0) return false;
                const auto m = static_cast<std::size_t>(material);
                if (system.look && system.look->materials[m].uncompiled) return false;
                return system.materials[m].look >= 0 || system.materials[m].described;
            };

            const auto drawn = [&](const Emitter& emitter) {
                if (emitter.kind != Kind::Mesh) return drawable(emitter.material);
                if (std::ranges::any_of(emitter.sectionMaterials, drawable)) return true;
                const bool bends = std::ranges::any_of(emitter.sectionMaterials, [&system](int material) { return material >= 0 && Bends(system.materials[static_cast<std::size_t>(material)].name); });
                return !bends && system.meshes[static_cast<std::size_t>(emitter.mesh)].image >= 0;
            };

            for (Emitter& emitter : system.emitters)
                emitter.unseen = emitter.unseen || !drawn(emitter);
        }

        // Whether the system names emitters its package doesn't hold: the cook leaves those Startup.upk has out of the
        // copies in maps, as with the spawn gates' curtain.
        bool LacksEmitters(const Json& reply) {
            return Members(Field(Properties(Child(reply, "system")), "emitters")).size() > Child(reply, "emitters").size();
        }

        // The level of detail a system shows up close, as UParticleSystemComponent::DetermineLODLevelForLocation picks it: the
        // last whose distance is reached, which of a system that never set its distances is the coarsest.
        int LevelUpClose(const Json& reply, int particleLodBias) {
            const Json& distances = Members(Field(Properties(Child(reply, "system")), "loddistances"));
            const int last = (std::max)(static_cast<int>(distances.size()) - 1, 0);
            int level = 0;
            while (level < last && Number(&distances[static_cast<std::size_t>(level) + 1], 0) <= 0)
                ++level;
            return std::clamp(level + particleLodBias, 0, last);
        }

        // System::farther. The engine adds the bias to the level that the distance gives (UParticleSystemComponent::SetLODLevel).
        std::vector<float> FartherLevels(const Json& reply, int particleLodBias) {
            const Json& own = Properties(Child(reply, "system"));
            std::vector<float> farther;
            if (Has(TextValue(Field(own, "lodmethod")), "directset")) return farther;
            const Json& distances = Members(Field(own, "loddistances"));
            const int count = static_cast<int>(distances.size());
            for (int level = LevelUpClose(reply, particleLodBias) + 1; level < count && level - particleLodBias < count; ++level)
                farther.push_back(Number(&distances[static_cast<std::size_t>(level - particleLodBias)], 0));
            return farther;
        }

        // Whether two levels of detail give a module's properties the same values.
        bool Alike(const Json& a, const Json& b) {
            if (a.type() != b.type() || a.size() != b.size()) return false;
            if (!a.is_structured()) return a == b;
            if (a.is_object() && a.contains("name") && a["name"] == b.value("name", Json())) {
                // Each level has its own objects for these, whose values are baked beside them.
                const std::string name = Lower(a.value("name", std::string()));
                if (name == "distribution" || name == "lodvalidity" || name == "trimmedvertices") return true;
            }
            return std::equal(a.begin(), a.end(), b.begin(), Alike);
        }

        bool AlikeLevels(const Json& a, const Json& b) {
            const auto alike = [](const Json& one, const Json& other) { return Child(one, "index") == Child(other, "index") || (Child(one, "class") == Child(other, "class") && Alike(Properties(one), Properties(other))); };
            const Json &modules = Child(a, "modules"), &others = Child(b, "modules");
            return alike(Child(a, "required"), Child(b, "required")) && alike(Child(a, "spawn"), Child(b, "spawn")) && alike(Child(a, "typeData"), Child(b, "typeData")) && std::equal(modules.begin(), modules.end(), others.begin(), others.end(), alike);
        }

        // Gives an emitter one of its own for each of `count` levels of detail from `first` on that differs from the one before,
        // with Emitter::levels and Emitter::number.
        void SplitLevels(Json& emitters, std::size_t first, std::size_t count) {
            Json split = Json::array();
            for (std::size_t number = 0; number < emitters.size(); ++number) {
                Json& emitter = emitters[number];
                Json lods = Json::array();
                if (const auto found = emitter.find("lods"); found != emitter.end() && found->is_array()) lods.swap(*found);
                bool on = false;
                std::size_t taken = lods.size(); // The level the last split has: moved there, it is null here.
                for (std::size_t level = 0; level < count && !lods.empty(); ++level) {
                    // One with fewer levels stays at its last.
                    const std::size_t at = (std::min)(first + level, lods.size() - 1);
                    const unsigned bit = 1u << level;
                    const bool wasOn = std::exchange(on, Flag(Field(Properties(Child(lods[at], "props")), "benabled"), true));
                    if (level > 0 && !on) continue;
                    // One that came without modules has those of the level before it.
                    std::size_t made = at;
                    while (made > 0 && lods[made].is_object() && !lods[made].contains("modules"))
                        --made;
                    if (level > 0 && wasOn && (made == taken || AlikeLevels(split.back()["lods"][0], lods[made]))) {
                        split.back()["levels"] = split.back()["levels"].get<unsigned>() | bit;
                        continue;
                    }
                    Json lod;
                    if (lods[at].is_object()) {
                        Json props = std::move(lods[at]["props"]);
                        lod = made == taken ? split.back()["lods"][0] : std::move(lods[made]);
                        lod["props"] = std::move(props);
                        lods[at] = Json();
                        taken = at;
                    }
                    Json own = emitter;
                    own["levels"] = bit;
                    own["number"] = number;
                    own["lods"] = Json::array({std::move(lod)});
                    split.push_back(std::move(own));
                }
            }
            emitters = std::move(split);
        }
    } // namespace

    std::optional<Files> ReadFiles(const Call& call, const std::string& asked, int particleLodBias) {
        constexpr int MeshImageSize = 128;
        const auto mark = asked.find('?');
        const std::string name = asked.substr(0, mark);
        std::map<std::string, float> set;
        for (std::size_t at = mark; at < asked.size();) {
            const std::size_t next = (std::min)(asked.find('&', at + 1), asked.size()), equals = asked.find('=', at + 1);
            if (equals < next) set[asked.substr(at + 1, equals - at - 1)] = std::strtof(asked.c_str() + equals + 1, nullptr);
            at = next;
        }
        auto found = FindObject(call, name, "ParticleSystem");
        if (!found) return std::nullopt;
        // Each package stays open until everything of this system is read: its materials are mostly copies in the same one.
        std::set<std::string> opened{found->package};
        struct Closer {
            const Call& call;
            std::set<std::string>& packages;
            ~Closer() {
                for (const auto& package : packages)
                    call("package.close", {{"path", package}});
            }
        } closer{call, opened};
        auto reply = call("particle.system", {{"path", found->package}, {"index", found->index}, {"shareLevels", true}});
        if (!reply.error.empty()) return std::nullopt;
        if (LacksEmitters(reply.result)) {
            const std::string startup = GameFiles::Utf8(Runtime::CookedFolder() / L"Startup.upk");
            opened.insert(startup);
            auto whole = call("particle.system", {{"path", startup}, {"object", name}, {"shareLevels", true}});
            if (whole.error.empty()) {
                found->package = startup;
                reply = std::move(whole);
            }
        }
        if (const auto emitters = reply.result.find("emitters"); emitters != reply.result.end()) SplitLevels(*emitters, static_cast<std::size_t>(LevelUpClose(reply.result, particleLodBias)), FartherLevels(reply.result, particleLodBias).size() + 1);
        Files files{found->package, std::move(reply.result), std::move(reply.payloads), {}};
        LowerKeys(files.system, "materials");
        LowerKeys(files.system, "meshes");
        std::map<int, std::string> distributions;
        FindDistributions(Child(files.system, "emitters"), distributions);
        for (const auto& [ref, path] : distributions) {
            const auto object = call("object.get", {{"path", found->package}, {"index", ref - 1}});
            if (!object.error.empty()) continue;
            if (auto curve = UnbakedCurve(object.result)) {
                files.unbaked[path] = std::move(*curve);
                continue;
            }
            if (Has(Lower(object.result.value("class", std::string())), "parameter")) files.fed[path] = TakenBy(Properties(object.result), 0);
            auto value = ParameterConstant(object.result, set);
            if (!value) continue;
            files.parameters[path] = std::move(value->axes);
            if (value->given) files.givenParameters.insert(path);
        }
        const Json& meshes = Child(files.system, "meshes");
        for (const auto& emitter : Child(files.system, "emitters")) {
            if (!IsMeshEmitter(emitter)) continue;
            const std::string mesh = TextValue(Field(Properties(emitter.at("lods").at(0).at("typeData")), "mesh"));
            const auto where = meshes.find(mesh);
            if (mesh.empty() || files.meshes.contains(mesh) || where == meshes.end()) continue;
            opened.insert(where->value("path", std::string()));
            auto glb = call("mesh.preview", {{"path", where->value("path", std::string())}, {"index", where->value("index", -1)}, {"lod", 0}, {"textures", true}, {"textureSize", MeshImageSize}, {"skin", false}});
            if (glb.error.empty() && !glb.payloads.empty()) files.meshes[mesh] = std::move(glb.payloads[0]);
        }

        // Materials are shared between systems.
        static std::mutex knownMutex;
        static std::map<std::string, std::optional<Tint>> known;
        for (const auto& [material, unused] : Child(files.system, "materials").items()) {
            const std::string name = Lower(material);
            // The generic materials' colour parameters are defaults the particle's colour stands in for.
            if (name.starts_with("fx_gen_")) continue;
            std::optional<std::optional<Tint>> tint;
            {
                std::scoped_lock lock(knownMutex);
                if (const auto entry = known.find(name); entry != known.end()) tint = entry->second;
            }
            if (!tint) {
                tint = ReadTint(call, name, opened);
                std::scoped_lock lock(knownMutex);
                known.emplace(name, *tint);
            }
            if (*tint) files.tints[name] = **tint;
        }
        return files;
    }

    // Where an effect image keeps its shape, written into its alpha for the GPU. The tool keeps a compressed image's alpha when it
    // has one. Without, the game's effect images keep a different shape in each colour channel, and the material picks one,
    // which isn't readable here: the channel taken is the one darkest along the top and bottom edges for its brightness, as a
    // shape fades out there and a ribbon's image repeats only across, else the brightest channel.

    // Every material a system's emitters name, as the tool writes them, and its meshes' own, which an emitter that
    // names none draws with.
    std::vector<std::string> MaterialNamesIn(const Files& files) {
        std::set<std::string> names;
        for (const auto& [name, unused] : Child(files.system, "materials").items())
            names.insert(Lower(name));
        for (const auto& [unused, mesh] : files.meshes)
            for (std::string& name : Glb::MaterialNames(mesh))
                names.insert(Lower(std::move(name)));
        for (const auto& emitter : Child(files.system, "emitters")) {
            const auto lods = emitter.find("lods");
            if (lods == emitter.end() || !lods->is_array() || lods->empty()) continue;
            const Json& lod = lods->at(0);
            names.insert(TextValue(Field(Properties(Child(lod, "required")), "material")));
            for (const auto& module : Child(lod, "modules"))
                if (module.is_object() && Lower(module.value("class", std::string())) == "particlemodulemeshmaterial")
                    for (const auto& each : Members(Field(Properties(module), "meshmaterials")))
                        names.insert(TextValue(&each));
        }
        names.erase(std::string());
        return {names.begin(), names.end()};
    }

    std::shared_ptr<const System> Parse(const Files& files, const std::shared_ptr<const EffectLook::Fetched>& startup, const Limits& limits) {
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) throw std::runtime_error("codecs");
        auto system = std::make_shared<System>();
        Parser parser{files, *system, factory.Get()};
        for (const auto& emitter : Child(files.system, "emitters"))
            if (emitter.is_object()) parser.Add(emitter);
        parser.FindOthers();
        ReadLook(files.package, *system, startup, limits);
        DropUnseen(*system);
        parser.KeepDrawnImages();
        SetAskedFor(*system);
        system->farther = FartherLevels(files.system, limits.particleLodBias);
        const Json& own = Properties(Child(files.system, "system"));
        system->keepsStartingLevel = Has(TextValue(Field(own, "lodmethod")), "activateautomatic");
        system->warmup = (std::max)(Number(Field(own, "warmuptime"), 0), 0.0f);
        system->delay = (std::max)(Number(Field(own, "delay"), 0), 0.0f);
        system->delayLow = Flag(Field(own, "busedelayrange"), false) ? std::clamp(Number(Field(own, "delaylow"), 0), 0.0f, system->delay) : system->delay;
        if (Flag(Field(own, "busefixedrelativeboundingbox"), false)) {
            // The tool writes the corners as it does a colour's channels, each a one-element list.
            std::vector<Vec3> corners;
            for (const auto& corner : Members(Field(own, "fixedrelativeboundingbox"))) {
                const Json& elems = Child(corner, "elems");
                const auto at = elems.is_array() && !elems.empty() ? ColorOf(&elems.front()) : std::nullopt;
                if (at) corners.push_back({(*at)[0], (*at)[1], (*at)[2]});
            }
            if (corners.size() == 2) system->box = System::Box{corners[0], corners[1]};
        }
        for (const auto& emitter : system->emitters)
            system->longest = (std::max)(system->longest, OneOffSpawning(*system, emitter, system->delay) + LongestLife(emitter));
        return system->emitters.empty() ? nullptr : system;
    }

} // namespace MatchLedger::Effects::Detail
