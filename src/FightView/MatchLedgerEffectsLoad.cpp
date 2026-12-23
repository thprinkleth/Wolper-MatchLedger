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

#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerGlb.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerUpkQuery.h"

namespace MatchLedger::Effects::Detail {
    namespace {
        using UpkQuery::Found;

        // The share of its picture a decal's shape takes. The plain drawing fades a sprite out toward its square's edge,
        // where a ring's rim is, so the shape is drawn smaller in a picture that much larger.
        constexpr float DecalFill = 0.8f;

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
            for (std::size_t i = 2; i < entries.size(); ++i)
                curve.values.push_back(Number(&entries[i], 0));
            const std::size_t whole = static_cast<std::size_t>(curve.width) * (paired ? 2 : 1);
            curve.values.resize(curve.values.size() / whole * whole);
            return curve;
        }

        // The seconds a curve's table runs to, where it holds its last value from; 0 for one that never changes.
        float CurveEnd(const Curve& curve) {
            const std::size_t chunk = static_cast<std::size_t>(curve.width) * (curve.op == 1 ? 1 : 2);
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
                if (FloatAt(curve, time, 0.5f, 0) >= level) break;
                from = time;
            }
            return from;
        }

        // Where an emitter's rate changes over its loop, the particles it has made by each step through it: the engine adds
        // rate times scale each tick (ParticleModuleSpawn), so one that starts at nothing makes its first particles late.
        void SumChangingRate(Emitter& emitter) {
            const float until = (std::min)(emitter.duration, (std::max)(CurveEnd(emitter.rate), CurveEnd(emitter.rateScale)));
            if (until <= 0) return;
            const auto rateAt = [&emitter](float time) { return (std::max)(0.0f, FloatAt(emitter.rate, time, 0.5f, 0) * FloatAt(emitter.rateScale, time, 0.5f, 1)); };
            // Twice as fine as the tables' usual twenty entries a second.
            const int steps = std::clamp(static_cast<int>(std::ceil(until * 40)), 8, 256);
            const float each = until / static_cast<float>(steps);
            emitter.made.assign(static_cast<std::size_t>(steps) + 1, 0.0f);
            for (int step = 1; step <= steps; ++step)
                emitter.made[static_cast<std::size_t>(step)] = emitter.made[static_cast<std::size_t>(step) - 1] + (rateAt(each * static_cast<float>(step - 1)) + rateAt(each * static_cast<float>(step))) / 2 * each;
            emitter.madeUntil = until;
            emitter.madeAfter = rateAt(until);
        }

        // A multiplier over relative life summed from its start at even steps, for how far a rate it scales has carried a
        // particle by then. Empty for no curve.
        std::vector<std::array<float, 3>> LifeIntegral(const Curve& multiplier) {
            if (!multiplier.Present()) return {};
            std::vector<std::array<float, 3>> sums{{0, 0, 0}};
            Vec3 sum;
            Vec3 previous = VectorAt(multiplier, 0, 0.5f, {1, 1, 1});
            for (int i = 1; i <= LifeIntegralSteps; ++i) {
                const Vec3 next = VectorAt(multiplier, static_cast<float>(i) / LifeIntegralSteps, 0.5f, {1, 1, 1});
                sum = sum + (previous + next) * (0.5f / LifeIntegralSteps);
                previous = next;
                sums.push_back({sum.x, sum.y, sum.z});
            }
            return sums;
        }

        // A life integral's own integral at the same steps.
        std::vector<std::array<float, 3>> SumOf(const std::vector<std::array<float, 3>>& integral) {
            if (integral.empty()) return {};
            std::vector<std::array<float, 3>> sums{{0, 0, 0}};
            for (std::size_t i = 1; i < integral.size(); ++i) {
                std::array<float, 3> next = sums.back();
                for (std::size_t axis = 0; axis < 3; ++axis)
                    next[axis] += (integral[i - 1][axis] + integral[i][axis]) * (0.5f / LifeIntegralSteps);
                sums.push_back(next);
            }
            return sums;
        }

        // Every particle parameter distribution an emitter's modules name, by the tool's reference and path.
        void FindParameterDistributions(const Json& value, std::map<int, std::string>& found) {
            if (value.is_object()) {
                const auto cls = value.find("class");
                if (cls != value.end() && cls->is_string() && Lower(cls->get<std::string>()).ends_with("particleparameter") && value.contains("ref") && value.contains("path")) {
                    found.emplace(value.value("ref", 0), Lower(value.value("path", std::string())));
                    return;
                }
            }
            if (value.is_structured())
                for (const auto& child : value)
                    FindParameterDistributions(child, found);
        }

        // The value a parameter distribution takes while the game hasn't set its parameter. The game sets some by name at run
        // time, mostly an area's radius, and never sets others; either way their effects are authored to look right with it.
        // A parameter the caller has set goes through the distribution's range as the engine's does: clamped to its input
        // range and carried over to its output range (0 to 1 each unless the data says otherwise), or as it is in direct mode.
        struct ParameterValue {
            std::vector<float> axes;
            bool given = false; // Set by the caller rather than the distribution's constant.
        };

        std::optional<ParameterValue> ParameterConstant(const Call& call, const std::string& package, int ref, const std::map<std::string, float>& set) {
            auto reply = call("object.get", {{"path", package}, {"index", ref - 1}});
            if (!reply.error.empty()) return std::nullopt;
            const Json& properties = Properties(reply.result);
            const auto axesOf = [&properties](std::string_view field, float otherwise) -> std::vector<float> {
                const Json* value = Field(properties, field);
                if (!value || !value->is_object()) return {otherwise, otherwise, otherwise};
                if (const auto number = value->find("v"); number != value->end() && number->is_number()) return {number->get<float>()};
                std::vector<float> axes;
                for (const char* axis : {"X", "Y", "Z"})
                    for (const auto& channel : Members(value))
                        if (channel.value("name", std::string()) == axis && channel.contains("elems") && channel.at("elems").is_array() && !channel.at("elems").empty()) axes.push_back(Number(&channel.at("elems").at(0), 0));
                return axes;
            };

            const Json* constant = Field(properties, "constant");
            const auto given = set.find(TextValue(Field(properties, "parametername")));
            const bool stored = constant && constant->is_object();
            if (!stored && given == set.end()) return std::nullopt;
            // A constant left at its default of zero isn't stored.
            const bool vector = Has(Lower(reply.result.value("class", std::string())), "vector");
            std::vector<float> axes = stored ? axesOf("constant", 0) : std::vector<float>(vector ? 3 : 1, 0.0f);
            if (axes.size() != 1 && axes.size() != 3) return std::nullopt;
            if (given == set.end()) return ParameterValue{axes};
            const bool direct = Has(TextValue(Field(properties, "parammode")), "direct");
            const auto lowIn = axesOf("mininput", 0), highIn = axesOf("maxinput", 1), lowOut = axesOf("minoutput", 0), highOut = axesOf("maxoutput", 1);
            for (std::size_t axis = 0; axis < axes.size(); ++axis) {
                const auto of = [axis](const std::vector<float>& values) { return values[(std::min)(axis, values.size() - 1)]; };
                if (direct || lowIn.empty() || highIn.empty() || lowOut.empty() || highOut.empty()) {
                    axes[axis] = given->second;
                    continue;
                }
                axes[axis] = of(highIn) <= of(lowIn) ? of(lowOut) : of(lowOut) + (std::clamp(given->second, of(lowIn), of(highIn)) - of(lowIn)) * (of(highOut) - of(lowOut)) / (of(highIn) - of(lowIn));
            }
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
        // constant says: the decals' team versions keep a stale constant (the enemy's venom pool green, its curve orange).
        // The curve's start, as it shows when laid down.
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
                for (const char* objectClass : {"MaterialInstanceTimeVarying", "Material", "DecalMaterial"})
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

        // Distortion bends what is behind it and the behind-wall copies show only through walls: neither has a colour to draw.
        bool Unseen(const std::string& material) {
            return Has(material, "distortion") || Has(material, "behindwall") || Has(material, "behind_wall") || Has(material, "refract") || Has(material, "invisible");
        }

        struct Parser {
            const Files& files;
            System& system;
            IWICImagingFactory* factory;
            std::map<std::string, int> materials, meshes;
            std::map<std::size_t, int> images; // By payload.
            // Emitters that spawn on another's particles (ParticleModuleLocationEmitter), with the other's name, and every
            // emitter's place by its name. The other's particles move little in their lives, so these spawn where it spawns.
            std::vector<std::pair<std::size_t, std::string>> spawnsOnOther;
            std::map<std::string, std::size_t> byName;
            // The emitter being read's, while its modules are.
            std::string otherSource;
            std::vector<std::string> meshMaterials;
            std::map<std::string, int> events; // An event's number by its name, from 1.

            int EventNamed(const std::string& name) {
                return events.try_emplace(name, static_cast<int>(events.size()) + 1).first->second;
            }

            // A colour fed by a particle parameter takes it only where the caller set it, as Seris's weapon sets her heal
            // beam's DistanceFade: those the game fades at run time and is never given here (shields, cloaks) would go dark.
            Curve CurveIn(const Json& properties, std::string_view name) const {
                const Json* value = Field(properties, name);
                const bool given = files.givenParameters.contains(TextValue(Field(Members(value), "distribution")));
                return given ? ParameterCurve(value) : CurveOf(value);
            }

            // A size fed by a particle parameter has no baked table and takes its constant, as the game does with a parameter
            // it never sets; ice storms, domes and blasts scale their meshes by an area's radius this way.
            Curve SizeCurveIn(const Json& properties, std::string_view name) const {
                return ParameterCurve(Field(properties, name));
            }

            Curve ParameterCurve(const Json* value) const {
                Curve curve = CurveOf(value);
                if (curve.Present()) return curve;
                const auto constant = files.parameters.find(TextValue(Field(Members(value), "distribution")));
                if (constant == files.parameters.end()) return curve;
                curve.values = constant->second;
                curve.width = static_cast<std::uint8_t>(constant->second.size());
                return curve;
            }

            int ImageOfPayload(std::size_t payload, int channel) {
                if (const auto known = images.find(payload); known != images.end()) return known->second;
                int index = -1;
                if (payload < files.payloads.size()) {
                    const auto& bytes = files.payloads[payload];
                    const Image decoded = DecodeImage(factory, bytes.data(), bytes.size());
                    if (!decoded.mips.empty()) {
                        index = static_cast<int>(system.images.size());
                        system.images.push_back(Square(decoded, channel));
                    }
                }
                images.emplace(payload, index);
                return index;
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
                    material.described = true;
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
                            const Vec3 turns{degrees.z / 360, degrees.x / 360, degrees.y / 360};
                            for (auto& vertex : mesh.vertices) {
                                const Vec3 at = Turn({vertex.position[0], vertex.position[1], vertex.position[2]}, turns);
                                const Vec3 normal = Turn({static_cast<float>(vertex.normal[0]), static_cast<float>(vertex.normal[1]), static_cast<float>(vertex.normal[2])}, turns);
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
                    emitter.startSize = SizeCurveIn(p, "startsize");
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
                } else if (kind == "particlemodulecolor") {
                    emitter.startColor = CurveIn(p, "startcolor");
                    emitter.startAlpha = CurveIn(p, "startalpha");
                } else if (kind == "particlemodulecoloroverlife") {
                    emitter.steps.push_back({Step::What::ColorOverLife, CurveIn(p, "coloroverlife"), CurveIn(p, "alphaoverlife")});
                } else if (kind == "particlemodulecolorscaleoverlife") {
                    emitter.steps.push_back({Step::What::ColorScaleOverLife, CurveIn(p, "colorscaleoverlife"), CurveIn(p, "alphascaleoverlife")});
                } else if (kind == "particlemodulevelocity") {
                    emitter.startVelocity = CurveIn(p, "startvelocity");
                    emitter.radialVelocity = CurveIn(p, "startvelocityradial");
                    emitter.velocityInWorld = Flag(Field(p, "binworldspace"), false);
                } else if (kind == "particlemodulevelocityoverlifetime") {
                    emitter.velocityLife = CurveIn(p, "veloverlife");
                    emitter.velocityLifeAbsolute = Flag(Field(p, "absolute"), false);
                } else if (kind == "particlemodulevelocityinheritparent") {
                    emitter.inheritVelocity = CurveIn(p, "scale");
                    if (!emitter.inheritVelocity.Present()) emitter.inheritVelocity = Curve{{1}, 1, 1};
                } else if (kind == "particlemoduleacceleration") {
                    emitter.acceleration = CurveIn(p, "acceleration");
                    emitter.accelerationInWorld = Flag(Field(p, "balwaysinworldspace"), false);
                } else if (kind == "particlemoduleaccelerationoverlifetime") {
                    emitter.accelerationLife = CurveIn(p, "acceloverlife");
                    emitter.accelerationLifeInWorld = Flag(Field(p, "balwaysinworldspace"), false);
                } else if (kind == "particlemodulelocation") {
                    if (Curve location = CurveIn(p, "startlocation"); location.Present()) emitter.startLocations.push_back(std::move(location));
                } else if (kind == "particlemodulelocationemitter") {
                    otherSource = Lower(TextValue(Field(p, "emittername")));
                } else if (kind == "particlemodulelocationprimitivesphere") {
                    Emitter::Sphere sphere;
                    sphere.radius = SizeCurveIn(p, "startradius");
                    sphere.velocityScale = CurveIn(p, "velocityscale");
                    sphere.startLocation = CurveIn(p, "startlocation");
                    sphere.velocity = Flag(Field(p, "velocity"), false);
                    sphere.surfaceOnly = Flag(Field(p, "surfaceonly"), false);
                    sphere.positive = {Flag(Field(p, "positive_x"), true), Flag(Field(p, "positive_y"), true), Flag(Field(p, "positive_z"), true)};
                    sphere.negative = {Flag(Field(p, "negative_x"), true), Flag(Field(p, "negative_y"), true), Flag(Field(p, "negative_z"), true)};
                    emitter.spheres.push_back(std::move(sphere));
                } else if (kind == "particlemodulelocationprimitivecylinder") {
                    Emitter::Cylinder cylinder;
                    cylinder.radius = SizeCurveIn(p, "startradius");
                    cylinder.height = SizeCurveIn(p, "startheight");
                    cylinder.velocityScale = CurveIn(p, "velocityscale");
                    cylinder.startLocation = CurveIn(p, "startlocation");
                    cylinder.velocity = Flag(Field(p, "velocity"), false);
                    cylinder.surfaceOnly = Flag(Field(p, "surfaceonly"), false);
                    const std::string axis = TextValue(Field(p, "heightaxis"));
                    cylinder.axis = Has(axis, "_x") ? 0 : Has(axis, "_y") ? 1 : 2;
                    emitter.cylinders.push_back(std::move(cylinder));
                } else if (kind == "particlemodulerotation") {
                    emitter.startRotation = CurveIn(p, "startrotation");
                } else if (kind == "particlemodulecameraoffset") {
                    emitter.cameraOffset = CurveIn(p, "cameraoffset");
                } else if (kind == "particlemodulerotationrate") {
                    emitter.rotationRate = CurveIn(p, "startrotationrate");
                } else if (kind == "particlemodulerotationratemultiplylife") {
                    emitter.rotationRateLife = CurveIn(p, "lifemultiplier");
                } else if (kind == "particlemodulemeshrotation") {
                    emitter.meshRotation = CurveIn(p, "startrotation");
                } else if (kind == "particlemodulemeshrotationrate") {
                    emitter.meshRotationRate = CurveIn(p, "startrotationrate");
                } else if (kind == "particlemodulemeshrotationratemultiplylife") {
                    emitter.meshRotationRateLife = CurveIn(p, "lifemultiplier");
                } else if (kind == "particlemodulebeamsource") {
                    emitter.beamSource.at = CurveIn(p, "source");
                    emitter.beamSource.stays = Flag(Field(p, "blocksource"), false);
                } else if (kind == "particlemodulebeamtarget") {
                    emitter.beamTarget.at = CurveIn(p, "target");
                    emitter.beamTarget.stays = Flag(Field(p, "blocktarget"), false);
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
                } else if (kind == "particlemodulelocationdirect") {
                    emitter.directLocation = CurveIn(p, "location");
                    emitter.directOffset = CurveIn(p, "locationoffset");
                } else if (kind == "particlemoduleeventgenerator") {
                    for (const auto& event : Members(Field(p, "events"))) {
                        const Json& members = Members(&event);
                        if (const auto moment = MomentOf(TextValue(Field(members, "type")))) emitter.raises.push_back({EventNamed(TextValue(Field(members, "customname"))), *moment});
                    }
                } else if (kind == "particlemoduleeventreceiverspawn") {
                    if (const auto moment = MomentOf(TextValue(Field(p, "eventgeneratortype")))) emitter.answers.push_back({EventNamed(TextValue(Field(p, "eventname"))), *moment, CurveIn(p, "spawncount")});
                } else if (kind == "particlemodulecollision") {
                    // Unwritten values are the class's defaults (Engine.upk's Default__ParticleModuleCollision): killed at the
                    // contact, a reach of 3.5 sizes, checked within 1000 units of the eye. One that only stops checking goes on
                    // through the map after its bounces.
                    const std::string completion = TextValue(Field(p, "collisioncompletionoption"));
                    if (!Flag(Field(p, "bcollidewithworld"), true) || emitter.kind == Kind::Beam || Has(completion, "halt")) return;
                    auto& collision = emitter.collision;
                    collision.on = true;
                    collision.kills = completion.empty() || Has(completion, "kill");
                    collision.reach = Number(Field(p, "dirscalar"), 3.5f);
                    collision.delay = FloatAt(CurveIn(p, "delayamount"), 0, 0.5f, 0);
                    collision.within = Number(Field(p, "maxcollisiondistance"), 1000);
                } else if (kind == "particlemoduleorbit") {
                    emitter.orbitOffset = CurveIn(p, "offsetamount");
                    emitter.orbitRotation = CurveIn(p, "rotationamount");
                    emitter.orbitRotationRate = CurveIn(p, "rotationrateamount");
                } else if (kind == "particlemoduleorientationaxislock") {
                    const std::string lock = TextValue(Field(p, "lockaxisflags"));
                    if (lock.empty() || Has(lock, "none")) return;
                    emitter.lockAxis = Has(lock, "_x") ? 0 : Has(lock, "_y") ? 1 : 2;
                    emitter.lockSign = Has(lock, "negative") ? -1.0f : 1.0f;
                    emitter.facing = Has(lock, "rotate") ? Facing::LockedRoll : Facing::LockedFacing;
                } else if (kind == "particlemodulespawnperunit") {
                    const float unit = Number(Field(p, "unitscalar"), 50);
                    const Curve perUnit = CurveIn(p, "spawnperunit");
                    const float share = FloatAt(perUnit, 0, 0.5f, 0);
                    // A share below one a unit still comes to one: a particle takes only a single unit off the way the engine
                    // has saved up for it.
                    emitter.perUnit = unit > 0 && share > 0 ? (std::max)(share, 1.0f) / unit : 0;
                    // One that dies away over the loop, as the dust of a dodge roll, soon asks for more way each time than is
                    // gone by then.
                    constexpr float TooLittle = 0.2f;
                    emitter.perUnitUntil = StaysBelow(perUnit, TooLittle);
                    // The engine's distances are a frame's (MovementTolerance x UnitScalar moves it, MaxFrameDistance is a
                    // jump), taken here at 60 frames a second.
                    constexpr float FramesPerSecond = 60;
                    emitter.ownRateOnlyStill = Flag(Field(p, "bignorespawnratewhenmoving"), false);
                    emitter.ownRate = emitter.ownRateOnlyStill || Flag(Field(p, "bprocessspawnrate"), true);
                    emitter.movingSpeed = Number(Field(p, "movementtolerance"), 0.1f) * unit * FramesPerSecond;
                    emitter.leastSpeed = Number(Field(p, "minframedistance"), 0) * FramesPerSecond;
                    emitter.jumpSpeed = Number(Field(p, "maxframedistance"), 0) * FramesPerSecond;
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
                const auto lods = source.find("lods");
                if (lods == source.end() || !lods->is_array() || lods->empty()) return;
                const Json& lod = lods->at(0);
                const Json& own = Properties(Child(source, "props"));
                const Json& required = Properties(Child(lod, "required"));
                // The engine asks the level alone whether it is on (UParticleSystemComponent::Tick), whatever its modules' own switches say.
                if (!Flag(Field(Properties(Child(lod, "props")), "benabled"), true)) return;
                Emitter emitter;
                const std::string name = TextValue(Field(own, "emittername"));
                if (Has(name, "behind")) return;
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
                    if (emitter.mesh < 0) return;
                } else if (type == "particlemoduletypedataribbon") {
                    emitter.kind = Kind::Ribbon;
                    emitter.tileDistance = Number(Field(data, "tilingdistance"), 0);
                    emitter.trailLimit = static_cast<int>(Number(Field(data, "maxparticleintrailcount"), 0));
                    // A trail that dies with its projectile, as most shots' do, would otherwise hang along the whole flight for its particles' life.
                    // The engine's default is true, which cooked data leaves out.
                    emitter.trailDiesWithSource = Flag(Field(data, "bdeadtrailsondeactivate"), true);
                    emitter.startsWithOne = Flag(Field(data, "bspawninitialparticle"), false);
                } else if (type == "particlemoduletypedatabeam2") {
                    emitter.kind = Kind::Beam;
                    emitter.beamCount = std::clamp(static_cast<int>(Number(Field(data, "maxbeamcount"), 1)), 1, MostBeams);
                    emitter.alwaysOn = Flag(Field(data, "balwayson"), false);
                    emitter.beamAhead = FloatAt(CurveIn(data, "distance"), 0, 0.5f, 25);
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
                emitter.nearCulled = Flag(Field(required, "benablenearparticleculling"), false);
                emitter.farCulled = Flag(Field(required, "benablefarparticleculling"), false);
                emitter.framesX = (std::max)(1, static_cast<int>(Number(Field(required, "subimages_horizontal"), 1)));
                emitter.framesY = (std::max)(1, static_cast<int>(Number(Field(required, "subimages_vertical"), 1)));
                emitter.randomFrame = Has(TextValue(Field(required, "interpolationmethod")), "random");
                const std::string alignment = TextValue(Field(required, "screenalignment"));
                emitter.facing = Has(alignment, "velocity") ? Facing::Velocity : Has(alignment, "rectangle") ? Facing::Rectangle : Facing::Camera;
                emitter.rectangle = emitter.facing != Facing::Camera;
                emitter.meshFacesVelocity = emitter.facing == Facing::Velocity;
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
                otherSource.clear();
                meshMaterials.clear();
                for (const auto& module : Child(lod, "modules"))
                    if (module.is_object()) Module(emitter, module);
                // A beam of a set length takes no target.
                if (Has(TextValue(Field(data, "beammethod")), "distance")) emitter.reaches = Emitter::Reaches::Ahead;
                const std::string material = TextValue(Field(required, "material"));
                bool drawn = false;
                if (emitter.kind == Kind::Mesh) {
                    drawn = GiveSectionMaterials(emitter, Flag(Field(data, "boverridematerial"), false) ? material : std::string());
                } else {
                    emitter.material = MaterialOf(material);
                    drawn = emitter.material >= 0;
                }
                // One with nothing to draw goes, unless its particles raise events others answer or it is a beam others may
                // sit at the end of: it is kept unseen.
                if (!drawn && emitter.raises.empty() && emitter.kind != Kind::Beam) return;
                emitter.unseen = !drawn;
                const std::string interpolation = TextValue(Field(required, "interpolationmethod"));
                const bool subImages = emitter.framesX * emitter.framesY > 1 && !interpolation.empty() && !Has(interpolation, "none");
                emitter.blendFrames = subImages && Has(interpolation, "blend");
                // Without an interpolation the engine draws the whole image whatever its sub-image counts say, as Io's
                // muzzle flash (2 by 2): one frame of it showed the middle of its glow in a corner, cut off square.
                if (!subImages) emitter.framesX = emitter.framesY = 1;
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
                // A colour a little below zero is still one: a hit's screen flash takes green and blue a tenth under to deepen its red.
                const auto negative = [](const Curve& curve) { return std::any_of(curve.values.begin(), curve.values.end(), [](float value) { return value < -0.25f; }); };
                emitter.colorIsData = negative(emitter.startColor) || std::any_of(emitter.steps.begin(), emitter.steps.end(), [&](const Step& step) { return (step.what == Step::What::ColorOverLife || step.what == Step::What::ColorScaleOverLife) && negative(step.value); });
                if (!emitter.velocityLifeAbsolute) emitter.velocityLifeIntegral = LifeIntegral(emitter.velocityLife);
                emitter.rotationLifeIntegral = LifeIntegral(emitter.rotationRateLife);
                emitter.meshRotationLifeIntegral = LifeIntegral(emitter.meshRotationRateLife);
                emitter.accelerationLifeSpeed = LifeIntegral(emitter.accelerationLife);
                emitter.accelerationLifeReach = SumOf(emitter.accelerationLifeSpeed);
                system.collides = system.collides || emitter.collision.on;
                system.emitters.push_back(std::move(emitter));
                byName.try_emplace(Lower(name), system.emitters.size() - 1);
                if (!otherSource.empty()) spawnsOnOther.emplace_back(system.emitters.size() - 1, otherSource);
            }

            // The source's own places replace the emitter's, which the engine's module overwrites. Twice, for a chain.
            void SpawnOnOthers() {
                for (int pass = 0; pass < 2; ++pass)
                    for (const auto& [index, source] : spawnsOnOther) {
                        const auto found = byName.find(source);
                        if (found == byName.end() || found->second == index) continue;
                        const Emitter& from = system.emitters[found->second];
                        Emitter& to = system.emitters[index];
                        if (from.kind == Kind::Beam) {
                            // Whose particle the engine keeps at its target (UParticleModuleTypeDataBeam2::Update).
                            to.onBeamsEnd = true;
                            to.reaches = from.reaches;
                            to.beamSource = from.beamSource;
                            to.beamTarget = from.beamTarget;
                            to.beamAhead = from.beamAhead;
                            continue;
                        }
                        to.startLocations = from.startLocations;
                        to.spheres = from.spheres;
                        to.cylinders = from.cylinders;
                    }
            }
        };

        // The game's shaders for every material, for the vertex factories its emitters draw with. An emitter left with
        // neither those nor the tool's description of its material can't be drawn and goes.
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
                return system.meshes[static_cast<std::size_t>(emitter.mesh)].image >= 0 || std::any_of(emitter.sectionMaterials.begin(), emitter.sectionMaterials.end(), drawable);
            };

            for (Emitter& emitter : system.emitters)
                if (!drawn(emitter)) emitter.unseen = true;
            // What sits at a beam's end has all it needs of that beam by now.
            std::erase_if(system.emitters, [](const Emitter& emitter) { return emitter.unseen && emitter.raises.empty(); });
        }

        // The game's ring packs hold a quarter of a ring in each colour channel, its middle at the image's far corner: a thin
        // rim that fades inward in red, which is the one taken, as the decal materials' own choice can't be read.
        Image WholeRing(const Image& decoded) {
            Image whole;
            if (decoded.mips.empty()) return whole;
            const Mip& quarter = decoded.mips.front();
            Mip level{ImageSize, ImageSize, std::vector<std::uint8_t>(ImageSize * ImageSize * 4)};
            for (unsigned y = 0; y < ImageSize; ++y)
                for (unsigned x = 0; x < ImageSize; ++x) {
                    const float px = std::abs((static_cast<float>(x) + 0.5f) / ImageSize * 2 - 1) / DecalFill, py = std::abs((static_cast<float>(y) + 0.5f) / ImageSize * 2 - 1) / DecalFill;
                    std::uint8_t value = 0;
                    if (px < 1 && py < 1) {
                        const unsigned sx = (std::min)(quarter.width - 1, static_cast<unsigned>((1 - px) * static_cast<float>(quarter.width))), sy = (std::min)(quarter.height - 1, static_cast<unsigned>((1 - py) * static_cast<float>(quarter.height)));
                        value = quarter.rgba[(static_cast<std::size_t>(sy) * quarter.width + sx) * 4];
                    }
                    std::uint8_t* pixel = &level.rgba[(static_cast<std::size_t>(y) * ImageSize + x) * 4];
                    pixel[0] = pixel[1] = pixel[2] = value;
                    pixel[3] = 255;
                }
            whole.mips.push_back(std::move(level));
            return whole;
        }

        // Whether the system names emitters its package doesn't hold: the cook leaves those Startup.upk has out of the
        // copies in maps, as with the spawn gates' curtain.
        bool LacksEmitters(const Json& reply) {
            return Members(Field(Properties(Child(reply, "system")), "emitters")).size() > Child(reply, "emitters").size();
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
        // Only the level of detail the game shows up close is drawn, the first unless the player's particle detail moves
        // it on; the others would triple the answer and its materials.
        const int firstLod = (std::max)(particleLodBias, 0);
        auto reply = call("particle.system", {{"path", found->package}, {"index", found->index}, {"lods", 1}, {"lod", firstLod}});
        if (!reply.error.empty()) return std::nullopt;
        if (LacksEmitters(reply.result)) {
            const std::string startup = GameFiles::Utf8(Runtime::CookedFolder() / L"Startup.upk");
            opened.insert(startup);
            auto whole = call("particle.system", {{"path", startup}, {"object", name}, {"lods", 1}, {"lod", firstLod}});
            if (whole.error.empty()) {
                found->package = startup;
                reply = std::move(whole);
            }
        }
        Files files{found->package, std::move(reply.result), std::move(reply.payloads), {}};
        LowerKeys(files.system, "materials");
        LowerKeys(files.system, "meshes");
        std::map<int, std::string> distributions;
        FindParameterDistributions(Child(files.system, "emitters"), distributions);
        for (const auto& [ref, path] : distributions) {
            auto value = ParameterConstant(call, found->package, ref, set);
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
        parser.SpawnOnOthers();
        ReadLook(files.package, *system, startup, limits);
        const Json& own = Properties(Child(files.system, "system"));
        system->warmup = (std::max)(Number(Field(own, "warmuptime"), 0), 0.0f);
        system->delay = (std::max)(Number(Field(own, "delay"), 0), 0.0f);
        system->delayLow = Flag(Field(own, "busedelayrange"), false) ? std::clamp(Number(Field(own, "delaylow"), 0), 0.0f, system->delay) : system->delay;
        for (const auto& emitter : system->emitters)
            system->longest = (std::max)(system->longest, OneOffSpawning(*system, emitter, system->delay) + LongestLife(emitter));
        return system->emitters.empty() ? nullptr : system;
    }

    // ---- Decals ----

    // "decal:<width>|<height>|<everyone>|<owner>|<friendly>|<enemy>", as InternDecal writes it.

    std::optional<DecalFiles> ReadDecal(const Call& call, const std::string& name) {
        std::vector<std::string> parts(1);
        for (const char c : name.substr(DecalPrefix.size())) {
            if (c == '|') {
                parts.emplace_back();
            } else {
                parts.back().push_back(c);
            }
        }
        if (parts.size() != 6) return std::nullopt;
        DecalFiles files;
        files.width = std::strtof(parts[0].c_str(), nullptr);
        files.height = std::strtof(parts[1].c_str(), nullptr);
        constexpr std::uint8_t Channels[] = {0, static_cast<std::uint8_t>(Channel::Owner), static_cast<std::uint8_t>(Channel::Friendly), static_cast<std::uint8_t>(Channel::Enemy)};
        std::set<std::string> opened;
        const auto find = [&](const std::string& material, std::initializer_list<const char*> classes) {
            std::optional<Found> found;
            for (const char* objectClass : classes)
                if (!found) found = FindObject(call, material, objectClass);
            if (found) opened.insert(found->package);
            return found;
        };

        for (std::size_t each = 0; each < std::size(Channels); ++each) {
            const std::string& material = parts[2 + each];
            const auto found = material.empty() ? std::nullopt : find(material, {"MaterialInstanceConstant", "MaterialInstanceTimeVarying", "DecalMaterial", "Material"});
            if (!found) continue;
            auto reply = call("material.preview", {{"path", found->package}, {"index", found->index}});
            if (!reply.error.empty()) continue;
            DecalFiles::Variant variant;
            variant.channels = Channels[each];
            variant.material = material;
            for (const auto& texture : reply.result.value("textures", Json::array())) {
                const auto png = texture.find("png");
                if (png == texture.end() || !png->is_object() || !png->contains("$bin") || png->at("$bin").get<std::size_t>() >= reply.payloads.size()) continue;
                variant.png = std::move(reply.payloads[png->at("$bin").get<std::size_t>()]);
                variant.mirrored = Has(Lower(texture.value("path", std::string())), "mirror");
                break;
            }
            if (variant.png.empty()) continue;
            // A team's version differs in its colour parameter, as the effects' materials do.
            if (const auto tint = ReadTint(call, material, opened)) variant.tint = *tint;
            const Json chain = reply.result.value("chain", Json::array());
            if (const auto base = chain.empty() ? std::nullopt : find(chain.back().value("object", std::string()), {"DecalMaterial", "Material"})) {
                auto object = call("object.get", {{"path", base->package}, {"index", base->index}});
                if (object.error.empty()) variant.additive = Has(TextValue(Field(Properties(object.result), "blendmode")), "additive");
            }
            files.variants.push_back(std::move(variant));
        }
        for (const auto& package : opened)
            call("package.close", {{"path", package}});
        if (files.variants.empty() || files.width <= 0 || files.height <= 0) return std::nullopt;
        return files;
    }

    // One flat picture per material, lying across the placement's up for as long as the effect stands.
    std::shared_ptr<const System> BuildDecal(const DecalFiles& files) {
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) throw std::runtime_error("codecs");
        auto system = std::make_shared<System>();
        system->ground = true;
        system->longest = EndlessSpawning + EndlessLife;
        for (const auto& variant : files.variants) {
            const Image decoded = DecodeImage(factory.Get(), variant.png.data(), variant.png.size());
            if (decoded.mips.empty()) continue;
            Material material;
            material.name = variant.material;
            material.described = true;
            material.blend = variant.additive ? Blend::Additive : Blend::Translucent;
            material.tint = variant.tint;
            material.image = static_cast<int>(system->images.size());
            system->images.push_back(variant.mirrored ? Square(WholeRing(decoded), 0) : Square(decoded, -1));
            const float fill = variant.mirrored ? DecalFill : 1;
            Emitter emitter;
            emitter.channels = variant.channels;
            emitter.material = static_cast<int>(system->materials.size());
            emitter.facing = Facing::LockedFacing;
            emitter.lockAxis = 2;
            emitter.localSpace = true;
            emitter.killOnDeactivate = true;
            emitter.loops = 1;
            emitter.bursts.push_back({1, -1, 0});
            emitter.endless = true;
            emitter.startSize = Curve{{files.width / fill, files.height / fill, 1}, 3, 1};
            system->materials.push_back(std::move(material));
            system->emitters.push_back(std::move(emitter));
        }
        return system->emitters.empty() ? nullptr : system;
    }

} // namespace MatchLedger::Effects::Detail
