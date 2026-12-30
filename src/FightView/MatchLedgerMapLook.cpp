#include "FightView/MatchLedgerMapLookInternal.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "Assets/MatchLedgerBaked.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerGameShaders.h"
#include "Assets/MatchLedgerMaterialUtil.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerGlb.h"
#include "Support/MatchLedgerText.h"
#include "ext/json.hpp"
#include "src/Game/GamePackage.h"

namespace MatchLedger::MapLook {
    namespace {
        namespace fs = std::filesystem;
        namespace Shaders = GameShaders;
        namespace Objects = PackageObjects;
        using Detail::BakeVertices;
        using Detail::CompileVertexShader;
        using Detail::Effects;
        using Detail::MakePlacement;
        using Detail::MeshFromGlb;
        using Detail::Multiply;
        using Detail::Placement;
        using Detail::ReadMatrix;
        using GameShaders::LightPolicy;
        using Json = nlohmann::json;

        constexpr unsigned LookupTableSize = 256;
        // Below this share of the geometry the format has probably changed, and the plain look is the honest one.
        constexpr double LeastCoverage = 0.5;
        constexpr std::uint32_t FrameDepthSlot = 1u << 1;

        // EDetailMode's DM_High, which every component is drawn at.
        constexpr int HighestDetailMode = 2;

        struct LevelPackage {
            std::string name;
            GamePackage::Package package;
        };

        // A component's DetailMode: an enum's name in this package version, a byte in older ones.
        int DetailModeIn(const GamePackage::Package& package, const Objects::Property& property) {
            if (property.value.size() == 1) return property.value[0];
            GamePackage::Reader value(property.value);
            const std::string name = package.ReadName(value);
            return name == "dm_high" ? 2 : name == "dm_medium" ? 1 : 0;
        }

        struct ObjectRef {
            LevelPackage* level = nullptr;
            std::size_t index = 0;

            explicit operator bool() const {
                return level != nullptr;
            }

            friend bool operator<(const ObjectRef& a, const ObjectRef& b) {
                return std::tie(a.level, a.index) < std::tie(b.level, b.index);
            }
        };

        using NamedObjects = std::unordered_map<std::string, ObjectRef>;

        Blend BlendOfName(const std::string& name) {
            if (name == "blend_translucent") return Blend::Translucent;
            if (name == "blend_additive") return Blend::Additive;
            if (name == "blend_modulate" || name == "blend_modulateandadd") return Blend::Modulate;
            if (name == "blend_masked" || name == "blend_softmasked") return Blend::Masked;
            return Blend::Opaque;
        }

        Blend BlendOfNumber(int number) {
            static constexpr Blend Values[] = {Blend::Opaque, Blend::Masked, Blend::Translucent, Blend::Additive, Blend::Modulate, Blend::Modulate, Blend::Masked};
            return number >= 0 && number < static_cast<int>(std::size(Values)) ? Values[number] : Blend::Opaque;
        }

        bool LooksLikeColour(std::string parameter, std::string texture) {
            parameter = Text::Lower(std::move(parameter));
            texture = Text::LastName(Text::Lower(std::move(texture)));
            if (Text::ContainsAny(parameter, {"mask", "msk", "normal", "nrm", "bump"}) || Text::ContainsAny(texture, {"_msk", "mask", "template"})) return false;
            return Text::ContainsAny(parameter, {"diffuse", "diff", "_dif", "albedo", "basecolor", "base color"}) || parameter.ends_with("dif") || parameter == "color" || parameter == "texture";
        }

        // A material's whole parent chain, nearest values first.
        struct ResolvedMaterial {
            std::string name, path;
            Shaders::ParameterValues values;
            std::map<std::string, ObjectRef> textures;
            std::vector<ObjectRef> uniformTextures;
            const Shaders::MaterialMap* shaders = nullptr;
            Blend blend = Blend::Opaque;
            bool twoSided = false;
            ObjectRef fallback;
        };

        struct PendingMaterial {
            const ResolvedMaterial* resolved = nullptr;
            Light light = Light::None;
            bool simpleLightMap = false;
            const Shaders::PixelShader* shader = nullptr;
            std::uint32_t buffer0Registers = 0;
            std::vector<std::array<float, 4>> constants;
            std::vector<Shaders::PlacedRoot> timed; // Of the constants, those that change with the time.
        };

        // What the game changes a mesh's colours by.
        struct Recolour {
            int capture = -1; // A capture point, in Loader::capturePoints_.
            int team = 0;     // A team-coloured mesh's own.
            auto operator<=>(const Recolour&) const = default;
        };

        struct PendingDraw {
            Draw draw;
            int pending = -1;
            std::array<ObjectRef, 2> pages;
            std::array<std::array<float, 3>, 2> scales{};
            std::array<float, 4> bounds{};
            Recolour recolour;
        };

        struct LoadedMesh {
            std::optional<Objects::Mesh> mesh;
            bool skeletal = false;
            std::vector<std::string> sectionMaterials; // Only a skeletal mesh names them this way.
            std::uint32_t firstIndex = 0;              // In Scene::indices.
            float low[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, high[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
        };

        struct PlacedPart {
            LevelPackage* level = nullptr;
            LevelPackage* meshLevel = nullptr;
            const Json* part = nullptr;
            const LoadedMesh* mesh = nullptr;
            Placement placement;
            std::size_t componentIndex = 0;
            std::array<float, 3> center{};
            float radius = 0;
            std::array<float, 4> bounds{}; // The engine's sphere for it: middle and radius.
            Recolour recolour;
            int mover = -1; // In Scene::movers.
            bool takesDecals = false, stopsLight = false;
        };

        class Loader {
        public:
            Loader(const GameFiles::Call& call, const std::function<bool()>& cancelled, GameFiles::LoadProgress* progress, Limits limits) : call_(call), cancelled_(cancelled), progress_(progress), limits_(limits), folder_(Runtime::CookedFolder()), textureFiles_(folder_) {}

            // Empty once cancelled; throws with a message when the look can't be read at all.
            std::shared_ptr<const Scene> Load(const std::string& map) {
                scene_ = std::make_shared<Scene>();
                scene_->effects = Effects();
                auto describedLevels = ReadLevels(map);
                if (cancelled_()) return nullptr;
                OpenLevels(describedLevels);
                if (cancelled_()) return nullptr;
                ReadWorldSettings();
                ReadCaches();
                if (cancelled_()) return nullptr;
                PlaceMeshes(describedLevels);
                if (cancelled_()) return nullptr;
                FinishMaterials();
                if (cancelled_()) return nullptr;
                FinishDraws();
                Summarize();
                return scene_;
            }

        private:
            void BeginStage() {
                if (progress_) progress_->Begin(++stageNumber_);
            }

            void Measure(float share) {
                if (progress_) progress_->within.store(share);
            }

            static float Share(std::size_t done, std::size_t of) {
                return static_cast<float>(done) / static_cast<float>(of);
            }

            Json ReadLevels(const std::string& map) {
                BeginStage();
                if (map.empty() || map.find_first_of("\\/:") != std::string::npos) throw std::runtime_error("This map's files were not found.");
                const auto package = folder_ / (fs::path(map).wstring() + L".upk");
                std::error_code missing;
                if (!fs::exists(package, missing)) throw std::runtime_error("This map's files were not found.");
                auto reply = call_("map.scene", {{"path", GameFiles::Utf8(package)}});
                if (!reply.error.empty()) throw std::runtime_error(reply.error);
                if (!reply.result.is_object() || !reply.result.contains("levels")) throw std::runtime_error("The map tool gave an answer that could not be read.");
                return std::move(reply.result.at("levels"));
            }

            LevelPackage* OpenPackage(const std::string& path) {
                const std::string key = Text::Lower(path);
                if (const auto known = packageAt_.find(key); known != packageAt_.end()) return known->second;
                auto level = std::make_unique<LevelPackage>();
                const fs::path file(std::u8string(path.begin(), path.end()));
                level->name = Text::Lower(GameFiles::Utf8(file.stem()));
                LevelPackage* opened = nullptr;
                if (level->package.Open(file)) {
                    if ((level->package.version & 0xFFFF) != MaterialUtil::PackageVersion) throw std::runtime_error("The game's files have changed.");
                    opened = level.get();
                    levels_.push_back(std::move(level));
                    Catalogue(*opened);
                }
                packageAt_[key] = opened;
                return opened;
            }

            void Catalogue(LevelPackage& level) {
                const auto& exports = level.package.exports;
                for (std::size_t i = 0; i < exports.size(); ++i) {
                    const std::string className = level.package.ClassName(exports[i]);
                    if (className == "material" || className.starts_with("materialinstance")) {
                        AddNamed(materials_, {&level, i});
                    } else if (className == "texture2d" || className == "lightmaptexture2d" || className == "texturecube") {
                        AddNamed(textures_, {&level, i});
                    } else if (className == "shadercache") {
                        caches_.push_back({&level, i});
                    } else if (className == "worldinfo") {
                        worldInfos_.push_back({&level, i});
                    } else if (className == "exponentialheightfogcomponent") {
                        fogs_.push_back({&level, i});
                    } else if (className == "tgspawngate") {
                        ReadGate(level, i);
                    } else if (className == "seqact_toggle" || className == "seqact_changecollision") {
                        ReadSwitch(level, i);
                    } else if (className == "tglevelstreamingworlddetail" && !limits_.detailLevels) {
                        ReadDetailLevel(level, i);
                    }
                }
            }

            void ReadSwitch(LevelPackage& level, std::size_t index) {
                auto& package = level.package;
                const auto visit = [&package](std::size_t object, const std::function<void(const Objects::Property&)>& read) {
                    const auto data = object < package.exports.size() ? package.ExportData(object) : std::nullopt;
                    if (data) Objects::ReadObjectProperties(package, package.exports[object], *data, read);
                };
                const auto readTarget = [&](const Objects::Property& property) {
                    std::int32_t target = 0;
                    if (property.name == "objvalue" && property.value.size() == sizeof(target)) std::memcpy(&target, property.value.data(), sizeof(target));
                    if (target > 0) switched_.insert({&level, static_cast<std::size_t>(target) - 1});
                };
                const auto readLink = [&](const Objects::Property& member) {
                    if (member.name != "linkedvariables") return;
                    GamePackage::Reader variables(member.value);
                    for (std::size_t left = variables.ReadSize(); left > 0 && !variables.Failed(); --left)
                        if (const auto variable = variables.Read<std::int32_t>(); variable > 0) visit(static_cast<std::size_t>(variable) - 1, readTarget);
                };
                visit(index, [&](const Objects::Property& property) {
                    if (property.name == "variablelinks") Objects::ReadList(package, property, readLink, [] {});
                });
            }

            void ReadGate(LevelPackage& level, std::size_t index) {
                const auto data = level.package.ExportData(index);
                if (!data) return;
                std::int32_t curtain = 0, mark = 0, team = 0;
                std::uint8_t kind = 0;
                Objects::ReadActorProperties(level.package, level.package.exports[index], *data, [&](const Objects::Property& property) {
                    if (property.name == "m_standardemitter" && property.value.size() == sizeof(curtain)) std::memcpy(&curtain, property.value.data(), sizeof(curtain));
                    if (property.name == "m_teamcoloredemitter" && property.value.size() == sizeof(mark)) std::memcpy(&mark, property.value.data(), sizeof(mark));
                    if (property.name == "m_ncurrenttaskforce" && property.value.size() == sizeof(team)) std::memcpy(&team, property.value.data(), sizeof(team));
                    if (property.name == "m_espawngatetype") {
                        GamePackage::Reader value(property.value);
                        const std::string name = level.package.ReadName(value);
                        kind = name == "spgt_attackers" ? 1 : name == "spgt_defenders" ? 2 : 0;
                    }
                });
                if (curtain > 0) gated_[{&level, static_cast<std::size_t>(curtain) - 1}] = {Runs::GateShut, kind};
                if (mark > 0) gated_[{&level, static_cast<std::size_t>(mark) - 1}] = {Runs::GateOpen, kind};
                gates_[{&level, index}] = {kind, team};
            }

            // The level a map streams in only from one of the game's world details on, 1 to 5.
            void ReadDetailLevel(LevelPackage& level, std::size_t index) {
                constexpr std::int32_t LeastWithTreeWind = 3;
                const auto data = level.package.ExportData(index);
                if (!data) return;
                std::int32_t least = 1;
                std::string name;
                Objects::ReadObjectProperties(level.package, level.package.exports[index], *data, [&](const Objects::Property& property) {
                    GamePackage::Reader value(property.value);
                    if (property.name == "minimumworlddetaillevel") least = value.Read<std::int32_t>();
                    if (property.name == "packagename") name = level.package.ReadName(value);
                });
                if (least >= LeastWithTreeWind) leftOut_.insert(std::move(name));
            }

            // Drops the levels the game leaves out at these settings.
            void OpenLevels(Json& levels) {
                BeginStage();
                // The first is the map's own, which names the others.
                for (auto level = levels.begin(); level != levels.end();) {
                    const std::string path = level->value("path", std::string());
                    if (path.empty() || leftOut_.contains(Text::Lower(GameFiles::Utf8(fs::path(std::u8string(path.begin(), path.end())).stem())))) {
                        level = levels.erase(level);
                    } else {
                        OpenPackage(path);
                        ++level;
                    }
                }
                if (levels_.empty()) throw std::runtime_error("This map's files could not be read.");
            }

            // Values that can't be read leave the engine's: the picture is only a little off without them.
            void ReadWorldSettings() {
                BeginStage();
                const auto linear = [](const std::array<std::uint8_t, 4>& bgra, float brightness) {
                    const auto channel = [&](std::size_t at) { return std::pow(bgra[at] / 255.0f, 2.2f) * brightness; };
                    return std::array<float, 3>{channel(2), channel(1), channel(0)};
                };
                for (const ObjectRef& info : worldInfos_) {
                    const auto data = info.level->package.ExportData(info.index);
                    const auto tone = data ? Objects::ReadWorldTone(info.level->package, info.level->package.exports[info.index], *data) : std::nullopt;
                    if (!tone || !tone->hasSettings) continue;
                    scene_->tone.highlights = tone->highlights;
                    scene_->tone.midtones = tone->midtones;
                    scene_->tone.shadows = tone->shadows;
                    scene_->tone.colorize = tone->colorize;
                    scene_->tone.desaturation = tone->desaturation;
                    scene_->tone.bloom = {linear(tone->bloomTint, tone->bloom ? tone->bloomScale : 0), tone->bloomThreshold, tone->bloomBlendThreshold, tone->bloomKernel};
                    if (tone->lookupTable != 0) lookupTable_ = TextureAt(*info.level, tone->lookupTable);
                    break;
                }
                for (const ObjectRef& fogRef : fogs_) {
                    if (!limits_.fog) break;
                    const auto data = fogRef.level->package.ExportData(fogRef.index);
                    const auto fog = data ? Objects::ReadHeightFog(fogRef.level->package, fogRef.level->package.exports[fogRef.index], *data) : std::nullopt;
                    if (!fog || !fog->enabled) continue;
                    Fog& out = scene_->fog;
                    out.present = true;
                    // Artists edit these two a thousand times larger, as the engine divides them back.
                    out.density = fog->density / 1000;
                    out.falloff = fog->falloff / 1000;
                    out.height = fog->height;
                    out.startDistance = fog->startDistance;
                    out.leastScene = 1 - fog->maxOpacity;
                    constexpr float RadiansPerDegree = 0.017453292f, Lowest = 0.0001f;
                    // Meant to make the colour half way between the two at the terminator angle from the light. The game divides a
                    // logarithm to base ten by a natural one, though, so its light reaches less far.
                    const float halfWay = std::clamp(0.5f - 0.5f * std::cos(fog->terminatorAngle * RadiansPerDegree), Lowest, 1 - Lowest);
                    out.lightExponent = std::log10(0.5f) / std::log(halfWay);
                    out.oppositeColor = linear(fog->oppositeColor, fog->oppositeBrightness);
                    out.lightColor = linear(fog->lightColor, fog->lightBrightness);
                    out.lightDirection = fog->lightDirection;
                    break;
                }
            }

            void ReadCaches() {
                BeginStage();
                bool read = false, unreadable = false;
                for (const ObjectRef& cache : caches_) {
                    const auto data = cache.level->package.ExportData(cache.index);
                    if (!data) continue;
                    const auto result = Shaders::ReadCache(*data, cache.level->package.names, maps_);
                    read = read || result == Shaders::CacheResult::Read;
                    unreadable = unreadable || result == Shaders::CacheResult::Unreadable;
                }
                if (!read || maps_.empty()) throw std::runtime_error(unreadable ? "The game's shader data has changed." : "This map has no shader data.");
            }

            // The mesh a placement names, by its number in its package or by its name.
            ObjectRef MeshAt(const Json& reference) {
                const auto path = reference.find("path");
                if (path == reference.end() || !path->is_string()) return {};
                LevelPackage* level = OpenPackage(path->get<std::string>());
                if (!level) return {};
                const auto& exports = level->package.exports;
                std::size_t index = exports.size();
                if (const auto number = reference.find("index"); number != reference.end() && number->is_number_unsigned()) {
                    index = number->get<std::size_t>();
                } else if (const auto object = reference.find("object"); object != reference.end() && object->is_string()) {
                    const std::string wanted = Text::LastName(Text::Lower(object->get<std::string>()));
                    const auto found = std::find_if(exports.begin(), exports.end(), [&](const GamePackage::Export& each) { return each.name == wanted && level->package.ClassName(each).ends_with("mesh"); });
                    index = static_cast<std::size_t>(found - exports.begin());
                }
                return index < exports.size() ? ObjectRef{level, index} : ObjectRef{};
            }

            LoadedMesh* MeshFor(const Json& reference, LevelPackage*& level) {
                const ObjectRef mesh = MeshAt(reference);
                if (!mesh) return nullptr;
                level = mesh.level;
                const auto [entry, added] = meshes_.try_emplace(mesh);
                if (added) {
                    LoadedMesh& loaded = entry->second;
                    const auto& meshExport = level->package.exports[mesh.index];
                    if (level->package.ClassName(meshExport) == "skeletalmesh") {
                        loaded.skeletal = true;
                        ReadSkeletalMesh(loaded, reference.at("path"), mesh.index);
                    } else if (auto data = level->package.ExportData(mesh.index)) {
                        loaded.mesh = Objects::ReadMesh(level->package, meshExport, std::move(*data));
                    }
                    if (loaded.mesh) AddMesh(loaded);
                }
                return entry->second.mesh ? &entry->second : nullptr;
            }

            // The simple shapes a mesh collides as, in its own space.
            const std::vector<std::array<float, 9>>& ShapesOf(const ObjectRef& mesh) {
                // Their index stands right behind the mesh's few properties, so its vertices needn't be read.
                constexpr std::size_t HeadBytes = 4096;
                const auto [entry, added] = shapes_.try_emplace(mesh);
                if (!added) return entry->second;
                GamePackage::Package& package = mesh.level->package;
                const auto& meshExport = package.exports[mesh.index];
                const auto head = package.Slice(meshExport.offset, (std::min)(meshExport.size, HeadBytes));
                const std::int32_t number = head ? Objects::ReadBodySetupIndex(package, meshExport, *head) : 0;
                if (number <= 0 || static_cast<std::size_t>(number) > package.exports.size()) return entry->second;
                const std::size_t setup = static_cast<std::size_t>(number) - 1;
                if (const auto data = package.ExportData(setup)) entry->second = Objects::ReadBodySetup(package, package.exports[setup], *data);
                return entry->second;
            }

            void ReadSkeletalMesh(LoadedMesh& loaded, const Json& path, std::size_t index) {
                auto reply = call_("mesh.preview", {{"path", path}, {"index", index}, {"textures", false}, {"skin", false}});
                if (!reply.error.empty() || reply.payloads.empty()) return;
                try {
                    const Glb::File glb = Glb::Open(std::move(reply.payloads[0]));
                    loaded.mesh = MeshFromGlb(glb, loaded.sectionMaterials);
                } catch (const std::exception&) {
                    loaded.mesh.reset();
                }
            }

            void AddMesh(LoadedMesh& loaded) {
                const Objects::Mesh& mesh = *loaded.mesh;
                loaded.firstIndex = static_cast<std::uint32_t>(scene_->indices.size());
                const std::size_t count = mesh.indices.size() / mesh.indexBytes;
                scene_->indices.resize(scene_->indices.size() + count);
                std::uint32_t* out = scene_->indices.data() + loaded.firstIndex;
                for (std::size_t i = 0; i < count; ++i) {
                    std::uint32_t value = 0;
                    std::memcpy(&value, mesh.indices.data() + i * mesh.indexBytes, mesh.indexBytes);
                    out[i] = value;
                }
                for (std::uint32_t i = 0; i < mesh.vertices; ++i) {
                    float p[3];
                    std::memcpy(p, mesh.positions.data() + std::size_t{i} * 12, 12);
                    for (int c = 0; c < 3; ++c) {
                        loaded.low[c] = (std::min)(loaded.low[c], p[c]);
                        loaded.high[c] = (std::max)(loaded.high[c], p[c]);
                    }
                }
            }

            void PlaceMeshes(const Json& levels) {
                BeginStage();
                // Of this stage's time: reading the meshes, and baking them the rest.
                constexpr float ReadingShare = 0.4f;
                std::size_t actorCount = 0, actorsDone = 0;
                for (const auto& level : levels)
                    if (const auto actors = level.find("actors"); actors != level.end() && actors->is_array()) actorCount += actors->size();
                const auto captureMeshes = FindCaptureMeshes(levels);
                for (const auto& level : levels) {
                    const auto path = level.find("path"), actors = level.find("actors");
                    if (path == level.end() || !path->is_string() || actors == level.end() || !actors->is_array()) continue;
                    LevelPackage* package = OpenPackage(path->get<std::string>());
                    if (!package) continue;
                    for (const auto& actor : *actors) {
                        if (cancelled_()) return;
                        Measure(ReadingShare * Share(actorsDone++, actorCount));
                        const auto parts = actor.find("parts");
                        const auto actorMatrix = actor.find("matrix");
                        if (parts == actor.end() || !parts->is_array() || actorMatrix == actor.end()) continue;
                        const auto actorWorld = ReadMatrix(*actorMatrix);
                        if (!actorWorld) continue;
                        const auto capture = captureMeshes.find({path->get<std::string>(), actor.value("export", std::size_t{0})});
                        const Recolour recolour{capture != captureMeshes.end() ? capture->second : -1, TeamOf(*package, actor)};
                        int mover = -1;
                        if (actor.value("class", std::string()).find("interpactor") != std::string::npos) {
                            mover = static_cast<int>(scene_->movers.size());
                            scene_->movers.push_back({package->name, actor.value("export", std::size_t{0})});
                        }
                        for (const auto& part : *parts) {
                            CollectPart(*package, actor, part, *actorWorld, recolour, mover);
                            CollectEmitter(*package, actor, part, *actorWorld, recolour.team);
                            CollectCameraStops(*package, actor, part, *actorWorld);
                        }
                    }
                }
                // Known sizes keep the vertices from being copied while they grow.
                std::size_t vertices = 0;
                for (const PlacedPart& placed : placedParts_)
                    vertices += placed.mesh->mesh->vertices;
                scene_->vertices.reserve(vertices);
                std::size_t partsDone = 0;
                for (const PlacedPart& placed : placedParts_) {
                    if (cancelled_()) return;
                    Measure(ReadingShare + (1 - ReadingShare) * Share(partsDone++, placedParts_.size()));
                    BakePart(placed);
                }
            }

            // Of a TgStaticMeshActor_TeamColor or a TgEmitter_TeamColor its nTaskForce, 0 for any other actor.
            static int TeamOf(LevelPackage& level, const Json& actor) {
                int team = 0;
                const std::size_t index = actor.value("export", level.package.exports.size());
                if (!actor.value("class", std::string()).ends_with("_teamcolor") || index >= level.package.exports.size()) return team;
                if (const auto data = level.package.ExportData(index))
                    Objects::ReadActorProperties(level.package, level.package.exports[index], *data, [&team](const Objects::Property& property) {
                        if (property.name == "ntaskforce" && property.value.size() == sizeof(team)) std::memcpy(&team, property.value.data(), sizeof(team));
                    });
                return team;
            }

            // The meshes each capture point recolours, by their actor's level and export, to the point's place in capturePoints_:
            // those the point lists, and for an entry the cook left empty, every mesh of their class near the point. Ice Mines'
            // only entry is empty while its mesh lies under the point, and the game recolours it.
            std::map<std::pair<std::string, std::size_t>, int> FindCaptureMeshes(const Json& levels) {
                constexpr float FarthestUnlisted = 1000;
                struct Placed {
                    std::string level, name;
                    std::size_t exportIndex = 0;
                    std::array<float, 3> at{};
                };
                std::vector<Placed> meshes, points;
                for (const auto& level : levels) {
                    const auto path = level.find("path"), actors = level.find("actors");
                    if (path == level.end() || !path->is_string() || actors == level.end() || !actors->is_array()) continue;
                    for (const auto& actor : *actors) {
                        const std::string kind = actor.value("class", std::string());
                        const auto location = actor.find("location");
                        if ((kind != "tgchaoscapturepoint" && kind != "tgstaticmeshactor_capturepoint") || location == actor.end() || !location->is_array() || location->size() != 3) continue;
                        Placed placed{path->get<std::string>(), Text::Lower(actor.value("name", std::string())), actor.value("export", std::size_t{0})};
                        for (std::size_t c = 0; c < 3; ++c)
                            placed.at[c] = (*location)[c].is_number() ? (*location)[c].get<float>() : 0;
                        (kind == "tgchaoscapturepoint" ? points : meshes).push_back(std::move(placed));
                    }
                }
                std::map<std::pair<std::string, std::size_t>, int> found;
                if (meshes.empty()) return found;
                for (const Placed& point : points) {
                    auto reply = call_("object.get", {{"path", point.level}, {"index", point.exportIndex}});
                    if (!reply.error.empty() || !reply.result.is_object()) continue;
                    const auto index = static_cast<int>(capturePoints_.size());
                    bool unlisted = false;
                    for (const auto& property : reply.result.value("properties", Json::array())) {
                        if (Text::Lower(property.value("name", std::string())) != "capturepointmeshactors") continue;
                        const Json entries = property.contains("value") ? property.at("value").value("v", Json::array()) : Json::array();
                        for (const auto& entry : entries) {
                            const Json object = entry.value("v", Json::object());
                            const std::string listed = Text::Lower(object.value("path", std::string()));
                            if (listed.empty() || listed == "none") {
                                unlisted = true;
                                continue;
                            }
                            const std::string name = listed.substr(listed.rfind('.') + 1);
                            for (const Placed& mesh : meshes)
                                if (mesh.level == point.level && mesh.name == name) found.try_emplace({mesh.level, mesh.exportIndex}, index);
                        }
                    }
                    if (unlisted) {
                        for (const Placed& mesh : meshes) {
                            const float dx = mesh.at[0] - point.at[0], dy = mesh.at[1] - point.at[1], dz = mesh.at[2] - point.at[2];
                            if (dx * dx + dy * dy + dz * dz < FarthestUnlisted * FarthestUnlisted) found.try_emplace({mesh.level, mesh.exportIndex}, index);
                        }
                    }
                    capturePoints_.push_back(point.at);
                }
                return found;
            }

            void CollectEmitter(LevelPackage& level, const Json& actor, const Json& part, const std::array<double, 16>& actorWorld, int team) {
                if (part.value("kind", std::string()) != "particles" || actor.value("hidden", false)) return;
                const auto system = part.find("template"), matrix = part.find("matrix"), component = part.find("export");
                if (system == part.end() || !system->is_string() || matrix == part.end() || component == part.end() || !component->is_number_unsigned()) return;
                Emitter emitter;
                emitter.system = Text::Lower(system->get<std::string>());
                emitter.taskForce = team;
                if (const auto gate = gated_.find({&level, actor.value("export", level.package.exports.size())}); gate != gated_.end()) std::tie(emitter.runs, emitter.gate) = gate->second;
                bool starts = true, hidden = false;
                int detailMode = 0;
                const auto readFlags = [&](const Objects::Property& property) {
                    if (property.name == "bautoactivate") starts = property.flag;
                    if (property.name == "hiddengame") hidden = property.flag;
                    if (property.name == "detailmode") detailMode = DetailModeIn(level.package, property);
                };
                const std::size_t componentIndex = component->get<std::size_t>();
                if (componentIndex < level.package.exports.size())
                    if (const auto data = level.package.ExportData(componentIndex)) Objects::ReadComponentProperties(level.package, level.package.exports[componentIndex], *data, readFlags);
                if ((!starts && emitter.runs == Runs::Always) || hidden || detailMode > limits_.detailMode) return;
                const auto partWorld = ReadMatrix(*matrix);
                if (!partWorld) return;
                const Placement placement = MakePlacement(Multiply(*partWorld, actorWorld));
                constexpr float Origin[3] = {0, 0, 0};
                emitter.at = placement.Apply(Origin);
                const auto lengthOf = [&](std::size_t axis) { return static_cast<float>(std::hypot(placement.linear[0][axis], placement.linear[1][axis], placement.linear[2][axis])); };
                const std::array<float, 3> lengths{lengthOf(0), lengthOf(1), lengthOf(2)};
                emitter.scale = (lengths[0] + lengths[1] + lengths[2]) / 3;
                if (emitter.scale <= 0) return;
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    emitter.stretch[axis] = lengths[axis] / emitter.scale;
                    if (lengths[0] > 0) emitter.forward[axis] = static_cast<float>(placement.linear[axis][0]) / lengths[0];
                    if (lengths[2] > 0) emitter.up[axis] = static_cast<float>(placement.linear[axis][2]) / lengths[2];
                }
                scene_->emitters.push_back(std::move(emitter));
            }

            // TgPlayerCamera.CameraTrace meets blocking volumes and the level's own meshes, hidden ones too, but no mesh of
            // an actor that isn't world geometry, as the game's TgStaticMeshActor isn't.
            void CollectCameraStops(LevelPackage& level, const Json& actor, const Json& part, const std::array<double, 16>& actorWorld) {
                const std::string kind = part.value("kind", std::string()), owner = actor.value("class", std::string());
                if (kind == "brush" && (owner == "blockingvolume" || owner == "tgplayerblockingvolume" || owner == "dynamicblockingvolume" || owner == "gamecamerablockingvolume" || owner == "tgspawngate")) {
                    const auto positions = part.find("positions"), indices = part.find("indices");
                    if (positions == part.end() || indices == part.end() || !StopsCamera(level, actor, part)) return;
                    const Placement placement = MakePlacement(actorWorld);
                    std::vector<std::array<float, 3>> corners(positions->size() / 3);
                    // In the view's axes and metres, but the actor's own space.
                    constexpr std::size_t Swap[3] = {0, 2, 1};
                    for (std::size_t i = 0; i < corners.size(); ++i)
                        for (std::size_t c = 0; c < 3; ++c)
                            corners[i][c] = (*positions)[i * 3 + Swap[c]].get<float>() * 100;
                    const std::size_t exportIndex = actor.value("export", level.package.exports.size());
                    const auto gate = gates_.find({&level, exportIndex});
                    const bool switched = gate != gates_.end() || switched_.contains({&level, exportIndex});
                    if (switched) scene_->switchedWalls.push_back({level.name, exportIndex});
                    if (gate != gates_.end()) std::tie(scene_->switchedWalls.back().gate, scene_->switchedWalls.back().team) = gate->second;
                    auto& stops = switched ? scene_->switchedWalls.back().triangles : scene_->cameraStops;
                    for (std::size_t i = 0; i + 2 < indices->size(); i += 3) {
                        const std::size_t a = (*indices)[i].get<std::size_t>(), b = (*indices)[i + 1].get<std::size_t>(), c = (*indices)[i + 2].get<std::size_t>();
                        if ((std::max)({a, b, c}) < corners.size()) AddCameraStop(stops, placement, corners[a].data(), corners[b].data(), corners[c].data());
                    }
                } else if (kind == "mesh" && (owner == "staticmeshactor" || owner == "staticmeshcomponent")) {
                    const auto reference = part.find("mesh"), matrix = part.find("matrix");
                    if (reference == part.end() || matrix == part.end() || !StopsCamera(level, actor, part)) return;
                    const auto partWorld = ReadMatrix(*matrix);
                    const ObjectRef mesh = MeshAt(*reference);
                    if (!partWorld || !mesh) return;
                    const Placement placement = MakePlacement(Multiply(*partWorld, actorWorld));
                    for (const auto& triangle : ShapesOf(mesh))
                        AddCameraStop(scene_->cameraStops, placement, triangle.data(), triangle.data() + 3, triangle.data() + 6);
                }
            }

            static void AddCameraStop(std::vector<std::array<float, 9>>& stops, const Placement& placement, const float* a, const float* b, const float* c) {
                auto& stop = stops.emplace_back();
                auto out = stop.begin();
                for (const float* corner : {a, b, c})
                    out = std::ranges::copy(placement.Apply(corner), out).out;
            }

            // Whether neither the actor nor the component is set to let a moving box through; their classes stop one.
            static bool StopsCamera(LevelPackage& level, const Json& actor, const Json& part) {
                bool stops = true;
                const auto readFlags = [&stops](const Objects::Property& property) {
                    for (const char* flag : {"bcollideactors", "bworldgeometry", "bblockcamera", "collideactors", "blocknonzeroextent"})
                        if (property.name == flag) stops = stops && property.flag;
                };
                const auto& exports = level.package.exports;
                const std::size_t component = part.value("export", exports.size()), owner = actor.value("export", exports.size());
                if (component < exports.size())
                    if (const auto data = level.package.ExportData(component)) Objects::ReadComponentProperties(level.package, exports[component], *data, readFlags);
                if (owner < exports.size() && owner != component)
                    if (const auto data = level.package.ExportData(owner)) Objects::ReadActorProperties(level.package, exports[owner], *data, readFlags);
                return stops;
            }

            static int ComponentDetailMode(LevelPackage& level, std::size_t component) {
                int detailMode = 0;
                if (component >= level.package.exports.size()) return detailMode;
                if (const auto data = level.package.ExportData(component))
                    Objects::ReadComponentProperties(level.package, level.package.exports[component], *data, [&](const Objects::Property& property) {
                        if (property.name == "detailmode") detailMode = DetailModeIn(level.package, property);
                    });
                return detailMode;
            }

            // Whether the engine finds a placed mesh as it looks for what a decal touches or what shades a character: both ask
            // among what players collide with, and by their classes the still meshes do, but for the grass. Then the component
            // needs these settings, all of them on by default.
            static bool FoundInWorld(LevelPackage& level, const Json& actor, std::size_t component, std::initializer_list<std::string_view> settings) {
                const std::string kind = actor.value("class", std::string());
                bool collides = Text::ContainsAny(kind, {"staticmesh"}) && kind != "tgstaticmeshactorgrass";
                bool takes = true;
                const auto& exports = level.package.exports;
                if (const auto data = level.package.ExportData(component))
                    Objects::ReadComponentProperties(level.package, exports[component], *data, [&](const Objects::Property& property) {
                        if (property.name == "collideactors" || std::ranges::find(settings, property.name) != settings.end()) takes = takes && property.flag;
                    });
                const std::size_t owner = actor.value("export", exports.size());
                if (owner < exports.size() && owner != component)
                    if (const auto data = level.package.ExportData(owner))
                        Objects::ReadActorProperties(level.package, exports[owner], *data, [&collides](const Objects::Property& property) {
                            if (property.name == "bcollideactors") collides = property.flag;
                        });
                return takes && collides;
            }

            void CollectPart(LevelPackage& level, const Json& actor, const Json& part, const std::array<double, 16>& actorWorld, const Recolour& recolour, int mover) {
                if (part.value("kind", std::string()) != "mesh" || part.value("hidden", false)) return;
                const std::string meshName = Text::LastName(Text::Lower(part.value("meshName", std::string())));
                if (Text::ContainsAny(meshName, {"arealightcard", "lightblocker", "distanceblocker"})) return;
                const auto meshReference = part.find("mesh"), matrix = part.find("matrix"), exportNumber = part.find("export");
                if (meshReference == part.end() || matrix == part.end() || exportNumber == part.end() || !exportNumber->is_number_unsigned()) return;
                if (limits_.detailMode < HighestDetailMode && ComponentDetailMode(level, exportNumber->get<std::size_t>()) > limits_.detailMode) return;
                const auto partWorld = ReadMatrix(*matrix);
                if (!partWorld) return;
                ++placements_;
                LevelPackage* meshLevel = nullptr;
                LoadedMesh* loaded = MeshFor(*meshReference, meshLevel);
                if (!loaded) {
                    ++placementsWithoutMesh_;
                    return;
                }
                const Placement placement = MakePlacement(Multiply(*partWorld, actorWorld));
                float low[3] = {FLT_MAX, FLT_MAX, FLT_MAX}, high[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
                for (int corner = 0; corner < 8; ++corner) {
                    const float p[3] = {corner & 1 ? loaded->low[0] : loaded->high[0], corner & 2 ? loaded->low[1] : loaded->high[1], corner & 4 ? loaded->low[2] : loaded->high[2]};
                    const auto placed = placement.Apply(p);
                    for (int c = 0; c < 3; ++c) {
                        low[c] = (std::min)(low[c], placed[c]);
                        high[c] = (std::max)(high[c], placed[c]);
                    }
                }
                placedParts_.push_back({&level, meshLevel, &part, loaded, placement, exportNumber->get<std::size_t>()});
                PlacedPart& added = placedParts_.back();
                added.recolour = recolour;
                added.mover = mover;
                added.takesDecals = limits_.decals && !loaded->skeletal && mover < 0 && FoundInWorld(level, actor, added.componentIndex, {"bacceptsdynamicdecals"});
                added.stopsLight = !loaded->skeletal && FoundInWorld(level, actor, added.componentIndex, {"castshadow", "buseprecomputedshadows", "bacceptslights"});
                float squared = 0;
                for (int c = 0; c < 3; ++c) {
                    added.center[static_cast<std::size_t>(c)] = (low[c] + high[c]) * 0.5f;
                    squared += (high[c] - low[c]) * (high[c] - low[c]);
                }
                added.radius = std::sqrt(squared) * 0.5f;
                const Objects::Mesh& mesh = *loaded->mesh;
                if (mesh.boundsRadius > 0) {
                    // As the engine moves a sphere: the middle placed, the radius by the largest scale.
                    double largest = 0;
                    for (int c = 0; c < 3; ++c)
                        largest = (std::max)(largest, placement.linear[0][c] * placement.linear[0][c] + placement.linear[1][c] * placement.linear[1][c] + placement.linear[2][c] * placement.linear[2][c]);
                    const auto middle = placement.Apply(mesh.boundsOrigin.data());
                    added.bounds = {middle[0], middle[1], middle[2], static_cast<float>(mesh.boundsRadius * std::sqrt(largest))};
                } else {
                    added.bounds = {added.center[0], added.center[1], added.center[2], added.radius};
                }
            }

            void BakePart(const PlacedPart& placed) {
                LevelPackage& level = *placed.level;
                const Json& part = *placed.part;
                const LoadedMesh* loaded = placed.mesh;
                const Placement& placement = placed.placement;
                std::optional<Objects::Component> component;
                auto data = level.package.ExportData(placed.componentIndex);
                Light light = Light::Place;
                if (data)
                    Objects::ReadComponentProperties(level.package, level.package.exports[placed.componentIndex], *data, [&light](const Objects::Property& property) {
                        if (property.name == "bacceptslights" && !property.flag) light = Light::None;
                    });
                if (!loaded->skeletal) {
                    if (data) component = Objects::ReadComponent(level.package, level.package.exports[placed.componentIndex], std::move(*data));
                    if (!component) ++placementsWithoutLight_;
                }

                const Objects::Mesh& mesh = *loaded->mesh;
                if (component) {
                    if (component->light == Objects::LightKind::Texture && component->pages[0] != 0 && component->pages[1] != 0) light = Light::Texture;
                    if (component->light == Objects::LightKind::Vertex && component->sampleCount == mesh.vertices && component->samples.size() >= std::size_t{mesh.vertices} * 8) light = Light::Vertex;
                }
                const auto baseVertex = static_cast<std::int32_t>(scene_->vertices.size());
                BakeVertices(scene_->vertices, mesh, placement, component ? &*component : nullptr, light);

                const Json materials = part.value("materials", Json::array());
                for (std::size_t s = 0; s < mesh.sections.size(); ++s) {
                    const Objects::MeshSection& section = mesh.sections[s];
                    if (section.triangles == 0) continue;
                    std::string listed;
                    if (section.slot >= 0 && static_cast<std::size_t>(section.slot) < materials.size() && materials[static_cast<std::size_t>(section.slot)].is_string()) listed = Text::Lower(materials[static_cast<std::size_t>(section.slot)].get<std::string>());
                    // The game draws nothing in these, and their package isn't the map's, so they would come out plain grey (Dawnforge's stair ramps).
                    if (Text::ContainsAny(Text::LastName(listed), {"invisible"})) continue;
                    ObjectRef materialRef = FindNamed(materials_, listed);
                    if (!materialRef && s < loaded->sectionMaterials.size()) materialRef = FindNamed(materials_, Text::Lower(loaded->sectionMaterials[s]));
                    if (!materialRef) materialRef = ResolveMaterialIndex(*placed.meshLevel, section.material);
                    const ResolvedMaterial* resolved = Resolve(materialRef);
                    if (resolved && Text::ContainsAny(resolved->path, {"lightcard", "invisible"})) continue;

                    PendingDraw pending;
                    pending.draw.firstIndex = loaded->firstIndex + section.firstIndex;
                    pending.draw.indexCount = section.triangles * 3;
                    pending.draw.baseVertex = baseVertex;
                    pending.draw.flipped = placement.flipped;
                    pending.draw.takesDecals = placed.takesDecals && section.collides && (!resolved || resolved->blend <= Blend::Masked);
                    pending.draw.stopsLight = placed.stopsLight && section.collides;
                    pending.draw.center = placed.center;
                    pending.draw.radius = placed.radius;
                    pending.draw.mover = placed.mover;
                    pending.bounds = placed.bounds;
                    pending.recolour = placed.recolour;
                    pending.pending = PendingFor(resolved, light);
                    if (light == Light::Texture) SetLightPages(pending, level, *component);
                    pendingDraws_.push_back(pending);
                    indicesPlaced_ += pending.draw.indexCount;
                }
            }

            void SetLightPages(PendingDraw& pending, LevelPackage& level, const Objects::Component& component) {
                // The two directional pages; a simple light map only has the third.
                const bool simple = pendingMaterials_[static_cast<std::size_t>(pending.pending)].simpleLightMap;
                const std::size_t first = simple && component.pages[2] != 0 ? 2 : 0;
                pending.pages[0] = TextureAt(level, component.pages[first]);
                pending.scales[0] = component.scales[first];
                if (!simple) {
                    pending.pages[1] = TextureAt(level, component.pages[1]);
                    pending.scales[1] = component.scales[1];
                }
            }

            // A map can have two materials of one name in different groups (Brightmarsh's wood), so the last name only stands in where no whole path fits.
            static void AddNamed(NamedObjects& named, const ObjectRef& object) {
                const auto& package = object.level->package;
                const auto& entry = package.exports[object.index];
                named.try_emplace(package.ObjectPath(entry), object);
                named.try_emplace(entry.name, object);
            }

            static ObjectRef FindNamed(const NamedObjects& named, const std::string& path) {
                auto found = named.find(path);
                if (found == named.end()) found = named.find(Text::LastName(path));
                return found != named.end() ? found->second : ObjectRef{};
            }

            static ObjectRef FindImport(const NamedObjects& named, const LevelPackage& level, std::int32_t index) {
                const auto& imports = level.package.imports;
                std::string path;
                for (std::size_t depth = 0; index < 0 && static_cast<std::size_t>(-static_cast<std::int64_t>(index)) <= imports.size() && depth < imports.size(); ++depth) {
                    const auto& entry = imports[static_cast<std::size_t>(-static_cast<std::int64_t>(index)) - 1];
                    path = path.empty() ? entry.name : entry.name + '.' + path;
                    index = entry.outerIndex;
                }
                return FindNamed(named, path);
            }

            ObjectRef ResolveMaterialIndex(LevelPackage& level, std::int32_t index) {
                if (index > 0 && static_cast<std::size_t>(index) <= level.package.exports.size()) return {&level, static_cast<std::size_t>(index) - 1};
                return FindImport(materials_, level, index);
            }

            ObjectRef TextureAt(LevelPackage& level, std::int32_t index) {
                if (index > 0 && static_cast<std::size_t>(index) <= level.package.exports.size()) return {&level, static_cast<std::size_t>(index) - 1};
                return FindImport(textures_, level, index);
            }

            const ResolvedMaterial* Resolve(const ObjectRef& start) {
                if (!start) return nullptr;
                const auto [known, added] = resolved_.try_emplace(start);
                if (!added) return &known->second;
                ResolvedMaterial& result = known->second;
                const auto& startEntry = start.level->package.exports[start.index];
                result.name = startEntry.name;
                result.path = start.level->package.ObjectPath(startEntry);
                std::optional<Blend> blend;
                std::optional<bool> twoSided;
                ObjectRef at = start;
                std::vector<ObjectRef> colourCandidates;
                for (int depth = 0; depth < 16 && at; ++depth) {
                    const auto& entry = at.level->package.exports[at.index];
                    const auto data = at.level->package.ExportData(at.index);
                    const auto object = data ? Objects::ReadMaterial(at.level->package, entry, *data, at.level->package.ClassName(entry) != "material", limits_.materialQuality) : std::nullopt;
                    if (!object) break;
                    for (const auto& [name, value] : object->scalars)
                        result.values.scalars.try_emplace(name, value);
                    for (const auto& [name, value] : object->vectors)
                        result.values.vectors.try_emplace(name, value);
                    for (const auto& [name, value] : object->textures) {
                        const ObjectRef texture = TextureAt(*at.level, value);
                        result.textures.try_emplace(name, texture);
                        if (texture && !result.fallback && LooksLikeColour(name, texture.level->package.exports[texture.index].name)) result.fallback = texture;
                    }
                    if (!blend && !object->blendMode.empty()) blend = BlendOfName(object->blendMode);
                    if (!twoSided && object->twoSided) twoSided = object->twoSided;
                    if (!result.shaders && object->hasResource) {
                        const auto map = maps_.find(object->permutation);
                        if (map != maps_.end()) {
                            result.shaders = &map->second;
                            if (object->blendOverride >= 0) blend = BlendOfNumber(object->blendOverride);
                            for (const std::int32_t index : object->uniformTextures)
                                result.uniformTextures.push_back(TextureAt(*at.level, index));
                        }
                    }
                    if (object->parent == 0) {
                        if (result.uniformTextures.empty() && object->hasResource)
                            for (const std::int32_t index : object->uniformTextures)
                                colourCandidates.push_back(TextureAt(*at.level, index));
                        break;
                    }
                    at = ResolveMaterialIndex(*at.level, object->parent);
                }
                result.blend = blend.value_or(Blend::Opaque);
                result.twoSided = twoSided.value_or(false);
                if (!result.fallback) {
                    const auto& candidates = result.uniformTextures.empty() ? colourCandidates : result.uniformTextures;
                    for (const ObjectRef& texture : candidates) {
                        if (!texture) continue;
                        if (LooksLikeColour(texture.level->package.exports[texture.index].name, texture.level->package.exports[texture.index].name)) {
                            result.fallback = texture;
                            break;
                        }
                    }
                }
                return &result;
            }

            int PendingFor(const ResolvedMaterial* resolved, Light light) {
                const auto key = std::make_pair(resolved, light);
                if (const auto known = pendingIndex_.find(key); known != pendingIndex_.end()) return known->second;
                // The shader for vertex light takes a colour and how it changes with the direction, which says a place's light as well.
                const LightPolicy policy = light == Light::Texture ? LightPolicy::Texture : light == Light::None ? LightPolicy::None : LightPolicy::Vertex;
                PendingMaterial pending;
                pending.resolved = resolved;
                pending.light = light;
                if (resolved && resolved->shaders && resolved->shaders->table) {
                    const auto& shaders = resolved->shaders->shaders;
                    if (shaders[static_cast<std::size_t>(policy)]) {
                        pending.shader = &*shaders[static_cast<std::size_t>(policy)];
                    } else if (policy == LightPolicy::Texture && shaders[static_cast<std::size_t>(LightPolicy::SimpleTexture)]) {
                        pending.shader = &*shaders[static_cast<std::size_t>(LightPolicy::SimpleTexture)];
                        pending.simpleLightMap = true;
                    } else if (shaders[static_cast<std::size_t>(LightPolicy::None)]) {
                        // Unlit materials only have this one, whatever the placement stored.
                        pending.shader = &*shaders[static_cast<std::size_t>(LightPolicy::None)];
                        pending.light = Light::None;
                    }
                }
                const int index = static_cast<int>(pendingMaterials_.size());
                pendingMaterials_.push_back(std::move(pending));
                pendingIndex_.emplace(key, index);
                return index;
            }

            int TextureIndex(const ObjectRef& texture, const Quality::TextureSizing& sizing) {
                if (!texture) return -1;
                const auto [known, added] = textureIndex_.try_emplace(texture, -1);
                if (!added) return known->second;
                auto& package = texture.level->package;
                const auto data = package.ExportData(texture.index);
                auto image = data ? textureFiles_.Read(package, texture.level->name, package.exports[texture.index], *data, sizing) : std::nullopt;
                if (!image) return -1;
                known->second = static_cast<int>(scene_->textures.size());
                scene_->textures.push_back(std::move(*image));
                return known->second;
            }

            // A cube that can't be read stays black, which only takes the shine off what reflects it.
            int CubeIndex(const ObjectRef& cube) {
                if (!cube) return -1;
                const auto [known, added] = cubeIndex_.try_emplace(cube, -1);
                if (!added) return known->second;
                auto& package = cube.level->package;
                const auto data = package.ExportData(cube.index);
                const auto faces = data ? Objects::ReadCubeFaces(package, package.exports[cube.index], *data) : std::nullopt;
                if (!faces) return -1;
                Cube read;
                for (std::size_t face = 0; face < faces->faces.size(); ++face) {
                    const ObjectRef faceRef = TextureAt(*cube.level, faces->faces[face]);
                    if (!faceRef) return -1;
                    const auto faceData = faceRef.level->package.ExportData(faceRef.index);
                    auto image = faceData ? textureFiles_.Read(faceRef.level->package, faceRef.level->name, faceRef.level->package.exports[faceRef.index], *faceData, limits_.cubeFaces, faces->lod) : std::nullopt;
                    if (!image) return -1;
                    read.faces[face] = std::move(*image);
                    const StoredImage& first = read.faces[0];
                    if (read.faces[face].width != first.width || read.faces[face].height != first.height || read.faces[face].format != first.format || read.faces[face].levels.size() != first.levels.size()) return -1;
                }
                known->second = static_cast<int>(scene_->cubes.size());
                scene_->cubes.push_back(std::move(read));
                return known->second;
            }

            void FinishMaterials() {
                BeginStage();
                std::vector<Shaders::Guid> wanted;
                for (const PendingMaterial& pending : pendingMaterials_)
                    if (pending.shader) wanted.push_back(pending.shader->guid);
                std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash> code;
                if (!Shaders::ReadCode(folder_, wanted, code)) throw std::runtime_error("The game's shader code has changed.");

                BeginStage();
                std::map<std::tuple<std::string, Light>, int> vertexShaderIndex;
                std::unordered_map<Shaders::Guid, int, Shaders::GuidHash> pixelShaderIndex;
                scene_->materials.resize(pendingMaterials_.size());
                std::vector<std::vector<ObjectRef>> slotTextures(pendingMaterials_.size()), slotCubes(pendingMaterials_.size());
                for (std::size_t p = 0; p < pendingMaterials_.size(); ++p) {
                    if (cancelled_()) return;
                    PendingMaterial& pending = pendingMaterials_[p];
                    Material& material = scene_->materials[p];
                    material.light = pending.light;
                    if (pending.resolved) {
                        material.name = pending.resolved->name;
                        material.blend = pending.resolved->blend;
                        material.twoSided = pending.resolved->twoSided;
                    }
                    if (pending.shader) {
                        if (const auto reason = BindShader(pending, material, code, slotTextures[p], slotCubes[p], vertexShaderIndex, pixelShaderIndex); !reason.empty()) {
                            pending.shader = nullptr;
                            material.pixelShader = material.vertexShader = -1;
                            material.textures.clear();
                            material.cubes.clear();
                            slotTextures[p].clear();
                            slotCubes[p].clear();
                        }
                    }
                }

                BeginStage();
                for (std::size_t p = 0; p < pendingMaterials_.size(); ++p) {
                    if (cancelled_()) return;
                    Measure(Share(p, pendingMaterials_.size()));
                    Material& material = scene_->materials[p];
                    if (pendingMaterials_[p].shader) {
                        for (std::size_t i = 0; i < material.textures.size(); ++i) {
                            material.textures[i].texture = TextureIndex(slotTextures[p][i], limits_.layerTextures);
                            if (material.textures[i].texture < 0) {
                            }
                        }
                        for (std::size_t i = 0; i < material.cubes.size(); ++i)
                            material.cubes[i].texture = CubeIndex(slotCubes[p][i]);
                    } else if (pendingMaterials_[p].resolved) {
                        material.fallbackTexture = TextureIndex(pendingMaterials_[p].resolved->fallback, limits_.layerTextures);
                    }
                }
                scene_->tone.lookupTable = TextureIndex(lookupTable_, {LookupTableSize});
            }

            // Empty on success, or why the game's shader can't be used for this material.
            std::string BindShader(PendingMaterial& pending, Material& material, const std::unordered_map<Shaders::Guid, Shaders::Bytes, Shaders::GuidHash>& code, std::vector<ObjectRef>& slotTextures, std::vector<ObjectRef>& slotCubes, std::map<std::tuple<std::string, Light>, int>& vertexShaderIndex, std::unordered_map<Shaders::Guid, int, Shaders::GuidHash>& pixelShaderIndex) {
                const Shaders::PixelShader& shader = *pending.shader;
                const ResolvedMaterial& resolved = *pending.resolved;
                const Shaders::UniformTable& table = *resolved.shaders->table;
                const auto found = code.find(shader.guid);
                if (found == code.end()) return "its compiled code was not found";
                const auto declared = Shaders::ReadDeclarations(found->second);
                if (!declared) return "its compiled code could not be read";

                // What the cache says is bound has to be what the code declares, or the guess about the layout was wrong.
                std::uint32_t bound2d = 0, boundCube = 0;
                for (const auto& texture : shader.textures) {
                    if (texture.base >= 32 || texture.count != 1 || texture.extra >= 32 || texture.expression >= table.textures.size()) return "its texture slots don't add up";
                    bound2d |= 1u << texture.base;
                }
                if (shader.hasLightMap) {
                    if (shader.lightMapSlot + shader.lightMapSlots > 32 || shader.lightMapSampler >= 32) return "its light map slots don't add up";
                    for (unsigned i = 0; i < shader.lightMapSlots; ++i)
                        bound2d |= 1u << (shader.lightMapSlot + i);
                }
                for (const auto& cube : shader.cubes) {
                    if (cube.base >= 32 || cube.count != 1 || cube.extra >= 32) return "its reflection slots don't add up";
                    boundCube |= 1u << cube.base;
                }
                // A slot beyond the material's own is the frame's depth, for water and mist that fade out against what's behind them.
                material.readsFrameDepth = declared->textures2d == (bound2d | FrameDepthSlot) && !(bound2d & FrameDepthSlot);
                if ((bound2d != declared->textures2d && !material.readsFrameDepth) || boundCube != declared->texturesCube) {
                    char text[96];
                    std::snprintf(text, sizeof(text), "it declares textures %08x and cubes %08x, its table has %08x and %08x", declared->textures2d, declared->texturesCube, bound2d, boundCube);
                    return text;
                }

                // Each shader's inputs have to get one register each for a generated vertex shader to feed them.
                for (std::size_t i = 1; i < declared->inputs.size(); ++i)
                    if (declared->inputs[i].reg == declared->inputs[i - 1].reg) return "its inputs share a register";

                pending.buffer0Registers = declared->buffer0Registers;
                pending.constants.assign(declared->buffer0Registers, {});
                const auto registerOf = [&declared](std::uint16_t base) -> std::optional<std::size_t> {
                    if (base % 16 || base / 16u >= declared->buffer0Registers) return std::nullopt;
                    return base / 16u;
                };
                for (const auto& vector : shader.vectors) {
                    const auto reg = registerOf(vector.base);
                    if (!reg || vector.expression >= table.vectors.size()) return "its constants don't add up";
                    const int root = table.vectors[vector.expression];
                    pending.constants[*reg] = Shaders::Evaluate(table, root, resolved.values);
                    if (Shaders::ReadsTime(table, root)) pending.timed.push_back({static_cast<std::uint32_t>(*reg), -1, root});
                }
                for (const auto& scalars : shader.scalars) {
                    const auto reg = registerOf(scalars.base);
                    if (!reg || scalars.expression * std::size_t{4} >= table.scalars.size()) return "its constants don't add up";
                    for (std::size_t k = 0; k < 4; ++k) {
                        const std::size_t index = scalars.expression * std::size_t{4} + k;
                        if (index >= table.scalars.size()) continue;
                        const int root = table.scalars[index];
                        pending.constants[*reg][k] = Shaders::Evaluate(table, root, resolved.values)[0];
                        if (Shaders::ReadsTime(table, root)) pending.timed.push_back({static_cast<std::uint32_t>(*reg), static_cast<int>(k), root});
                    }
                }
                if ((shader.hasLightMap && !registerOf(shader.lightMapScaleBase)) || (shader.objectBoundsBase && !registerOf(shader.objectBoundsBase)) || (shader.cameraPlaceBase && !registerOf(shader.cameraPlaceBase))) return "its constants don't add up";

                const auto targetOf = [&table, &resolved](int root) {
                    ObjectRef target;
                    if (root < 0 || static_cast<std::size_t>(root) >= table.nodes.size()) return target;
                    const Shaders::Expression& node = table.nodes[static_cast<std::size_t>(root)];
                    if (node.kind == Shaders::Expression::Kind::TextureParameter) {
                        if (const auto parameter = resolved.textures.find(node.name); parameter != resolved.textures.end()) target = parameter->second;
                    }
                    if (!target && node.number >= 0 && static_cast<std::size_t>(node.number) < resolved.uniformTextures.size()) target = resolved.uniformTextures[static_cast<std::size_t>(node.number)];
                    return target;
                };
                for (const auto& texture : shader.textures) {
                    const int root = table.textures[texture.expression];
                    if (root < 0 || static_cast<std::size_t>(root) >= table.nodes.size()) return "its texture slots don't add up";
                    material.textures.push_back({static_cast<std::uint8_t>(texture.base), static_cast<std::uint8_t>(texture.extra)});
                    slotTextures.push_back(targetOf(root));
                }
                for (const auto& cube : shader.cubes) {
                    material.cubes.push_back({static_cast<std::uint8_t>(cube.base), static_cast<std::uint8_t>(cube.extra)});
                    slotCubes.push_back(cube.expression < table.cubes.size() ? targetOf(table.cubes[cube.expression]) : ObjectRef{});
                }
                material.samplerSlots = declared->samplers;
                if (shader.hasLightMap) {
                    material.lightMapSlot = shader.lightMapSlot;
                    material.lightMapSampler = shader.lightMapSampler;
                }
                if (const auto ambient = registerOf(shader.ambientBase); shader.ambientBase && ambient) material.ambientRegister = static_cast<int>(*ambient);

                std::string signature;
                for (const auto& input : declared->inputs)
                    signature += input.semantic + std::to_string(input.index) + ";";
                const auto vertexKey = std::make_tuple(signature, material.light);
                auto vertexAt = vertexShaderIndex.find(vertexKey);
                if (vertexAt == vertexShaderIndex.end()) {
                    int index = -1;
                    if (auto compiled = CompileVertexShader(declared->inputs, material.light)) {
                        index = static_cast<int>(scene_->vertexShaders.size());
                        scene_->vertexShaders.push_back({material.light, std::move(*compiled)});
                    }
                    vertexAt = vertexShaderIndex.emplace(vertexKey, index).first;
                }
                if (vertexAt->second < 0) return "no vertex shader could be made for it";
                material.vertexShader = vertexAt->second;

                const auto [pixelAt, addedPixel] = pixelShaderIndex.try_emplace(shader.guid, static_cast<int>(scene_->pixelShaders.size()));
                if (addedPixel) {
                    scene_->pixelShaders.push_back(found->second);
                }
                material.pixelShader = pixelAt->second;
                return {};
            }

            void FinishDraws() {
                BeginStage();
                std::size_t drawsDone = 0;
                for (const PendingDraw& pending : pendingDraws_) {
                    Measure(Share(drawsDone++, pendingDraws_.size()));
                    if (!pendingMaterials_[static_cast<std::size_t>(pending.pending)].shader) continue;
                    TextureIndex(pending.pages[0], limits_.lightMaps);
                    TextureIndex(pending.pages[1], limits_.lightMaps);
                }

                BeginStage();
                std::map<std::tuple<int, std::array<std::array<float, 3>, 2>, std::array<float, 4>, Recolour>, int> blockIndex;
                SharedForLive shared;
                scene_->draws.reserve(pendingDraws_.size());
                for (PendingDraw& pending : pendingDraws_) {
                    Draw draw = pending.draw;
                    draw.material = pending.pending;
                    const PendingMaterial& material = pendingMaterials_[static_cast<std::size_t>(pending.pending)];
                    if (material.shader) {
                        indicesWithGameShader_ += draw.indexCount;
                        for (std::size_t i = 0; i < 2; ++i) {
                            if (!pending.pages[i]) continue;
                            const auto known = textureIndex_.find(pending.pages[i]);
                            draw.lightMap[i] = known != textureIndex_.end() ? known->second : -1;
                        }
                        const auto key = std::make_tuple(pending.pending, material.shader->hasLightMap ? pending.scales : std::array<std::array<float, 3>, 2>{}, material.shader->objectBoundsBase ? pending.bounds : std::array<float, 4>{}, pending.recolour);
                        const auto [known, added] = blockIndex.try_emplace(key, static_cast<int>(scene_->constantBlocks.size()));
                        if (added) {
                            ConstantBlock block;
                            block.firstRegister = static_cast<std::uint32_t>(scene_->constants.size());
                            block.registers = material.buffer0Registers;
                            scene_->constants.insert(scene_->constants.end(), material.constants.begin(), material.constants.end());
                            if (material.shader->hasLightMap) {
                                const std::size_t first = block.firstRegister + material.shader->lightMapScaleBase / 16u;
                                for (std::size_t i = 0; i < material.shader->lightMapSlots && first + i < scene_->constants.size(); ++i)
                                    for (std::size_t c = 0; c < 3; ++c)
                                        scene_->constants[first + i][c] = pending.scales[i][c];
                            }
                            if (material.shader->objectBoundsBase) scene_->constants[block.firstRegister + material.shader->objectBoundsBase / 16u] = pending.bounds;
                            scene_->constantBlocks.push_back(block);
                            AddLiveBlock(pending.recolour, known->second, pending.pending, shared);
                        }
                        draw.constants = known->second;
                    }
                    scene_->draws.push_back(draw);
                }
                std::stable_sort(scene_->draws.begin(), scene_->draws.end(), [this](const Draw& a, const Draw& b) {
                    const Material& first = scene_->materials[static_cast<std::size_t>(a.material)];
                    const Material& second = scene_->materials[static_cast<std::size_t>(b.material)];
                    const auto order = [](const Material& material) { return std::make_tuple(material.blend > Blend::Masked, material.blend, material.pixelShader, material.vertexShader); };
                    return order(first) < order(second);
                });
            }

            // What live blocks share, each copied once.
            struct SharedForLive {
                std::map<const Shaders::UniformTable*, std::shared_ptr<const Shaders::UniformTable>> tables;
                std::map<int, std::shared_ptr<const Shaders::ParameterValues>> values; // By pending material.
            };

            // Kept only when something the shader reads changes: the time, what recolours it or the camera's place. BindShader
            // has checked the shader's lists against its table and its block.
            void AddLiveBlock(const Recolour& recolour, int block, int pendingIndex, SharedForLive& shared) {
                const PendingMaterial& material = pendingMaterials_[static_cast<std::size_t>(pendingIndex)];
                const Shaders::UniformTable& table = *material.resolved->shaders->table;
                LiveBlock live;
                live.roots = material.timed;
                live.moves = !live.roots.empty();
                if (recolour != Recolour{}) {
                    const bool captured = recolour.capture >= 0;
                    const auto recolours = [&table, captured](int root) {
                        if (!captured) return Shaders::ReadsScalar(table, root, "color_switch");
                        return Shaders::ReadsVector(table, root, "emissive_color") || Shaders::ReadsScalar(table, root, "capturepercent");
                    };
                    const std::size_t timed = live.roots.size();
                    for (const auto& vector : material.shader->vectors)
                        if (const int root = table.vectors[vector.expression]; recolours(root)) live.roots.push_back({vector.base / 16u, -1, root});
                    for (const auto& scalars : material.shader->scalars)
                        for (std::size_t k = 0; k < 4; ++k)
                            if (const std::size_t index = scalars.expression * std::size_t{4} + k; index < table.scalars.size() && recolours(table.scalars[index])) live.roots.push_back({scalars.base / 16u, static_cast<int>(k), table.scalars[index]});
                    if (live.roots.size() > timed && captured) live.point = capturePoints_[static_cast<std::size_t>(recolour.capture)];
                    if (live.roots.size() > timed && !captured) live.team = recolour.team;
                }
                if (material.shader->cameraPlaceBase) live.cameraRegister = material.shader->cameraPlaceBase / 16;
                if (live.roots.empty() && live.cameraRegister < 0) return;
                auto& sharedTable = shared.tables[&table];
                if (!sharedTable) sharedTable = std::make_shared<const Shaders::UniformTable>(table);
                auto& values = shared.values[pendingIndex];
                if (!values) {
                    values = std::make_shared<const Shaders::ParameterValues>(material.resolved->values);
                }
                live.block = block;
                live.table = sharedTable;
                live.values = values;
                const ConstantBlock& placed = scene_->constantBlocks[static_cast<std::size_t>(block)];
                live.constants.assign(scene_->constants.begin() + placed.firstRegister, scene_->constants.begin() + placed.firstRegister + placed.registers);
                scene_->liveBlocks.push_back(std::move(live));
            }

            void Summarize() {
                const auto lostMostOf = [](std::uint64_t kept, std::uint64_t all) { return static_cast<double>(kept) < LeastCoverage * static_cast<double>(all); };
                if (indicesPlaced_ == 0 || lostMostOf(indicesWithGameShader_, indicesPlaced_)) throw std::runtime_error("The game's shader data has changed.");
                if (lostMostOf(placements_ - placementsWithoutMesh_, placements_) || lostMostOf(placements_ - placementsWithoutLight_, placements_)) throw std::runtime_error("The game's map data has changed.");
            }

            const GameFiles::Call& call_;
            const std::function<bool()>& cancelled_;
            GameFiles::LoadProgress* progress_;
            Limits limits_;
            int stageNumber_ = 0;
            std::uint64_t indicesPlaced_ = 0;
            std::uint64_t indicesWithGameShader_ = 0;
            std::uint32_t placements_ = 0;
            std::uint32_t placementsWithoutMesh_ = 0;
            std::uint32_t placementsWithoutLight_ = 0;
            fs::path folder_;
            Objects::TextureFiles textureFiles_;
            std::shared_ptr<Scene> scene_;
            std::vector<std::unique_ptr<LevelPackage>> levels_;
            std::unordered_map<std::string, LevelPackage*> packageAt_;
            NamedObjects materials_;
            NamedObjects textures_;
            std::set<std::string> leftOut_; // Levels, by their names.
            std::vector<ObjectRef> caches_, worldInfos_, fogs_;
            std::map<ObjectRef, std::pair<Runs, std::uint8_t>> gated_; // The emitters spawn gates switch, with the gate's type.
            std::map<ObjectRef, std::pair<int, int>> gates_;           // The spawn gates' types and sides.
            std::set<ObjectRef> switched_;                             // The actors the map's script switches.
            ObjectRef lookupTable_;
            Shaders::MaterialMaps maps_;
            std::map<ObjectRef, LoadedMesh> meshes_;
            std::map<ObjectRef, std::vector<std::array<float, 9>>> shapes_;
            std::map<ObjectRef, ResolvedMaterial> resolved_;
            std::map<ObjectRef, int> textureIndex_, cubeIndex_;
            std::map<std::pair<const ResolvedMaterial*, Light>, int> pendingIndex_;
            std::vector<PlacedPart> placedParts_;
            std::vector<std::array<float, 3>> capturePoints_;
            std::vector<PendingMaterial> pendingMaterials_;
            std::vector<PendingDraw> pendingDraws_;
        };

        // Where Baked keeps a scene: its images, half of its bytes, one by one, so that a few threads read them back
        // while another reads the rest.
        class KeptScene {
        public:
            KeptScene(const std::string& map, Limits limits) : map_(map), limits_(limits) {}

            std::string Rest() const {
                return Baked::Key("map look", map_, limits_);
            }

            std::string ImageCount() const {
                return Baked::Key("map look images", map_, limits_);
            }

            std::string Image(std::size_t index) const {
                return Baked::Key("map look image", map_, limits_, index);
            }

        private:
            const std::string& map_;
            Limits limits_;
        };

        std::shared_ptr<Scene> FindKept(const KeptScene& kept) {
#ifdef _WIN32
            const auto count = Baked::Find<std::size_t>(kept.ImageCount());
            if (!count) return nullptr;
            std::vector<StoredImage> images(*count);
            std::atomic<std::size_t> next{0};
            std::atomic<bool> whole{true};
            const auto readImages = [&] {
                for (std::size_t i = next.fetch_add(1); i < images.size() && whole.load(); i = next.fetch_add(1)) {
                    GameFiles::RestIfBusy();
                    if (auto image = Baked::Find<StoredImage>(kept.Image(i))) {
                        images[i] = std::move(*image);
                    } else {
                        whole.store(false);
                    }
                }
            };
            constexpr std::size_t MostOthers = 4;
            std::vector<std::future<void>> others(GameFiles::GivesWay() ? 0 : MostOthers);
            for (auto& other : others)
                other = std::async(std::launch::async, readImages);
            const auto scene = Baked::Find<Scene>(kept.Rest());
            readImages();
            for (auto& other : others)
                other.get();
            if (!scene || !whole.load()) return nullptr;
            scene->textures = std::move(images);
            scene->effects = Effects();
            return scene;
#else
            // The browser keeps none.
            (void)kept;
            return nullptr;
#endif
        }

        void Keep(const KeptScene& kept, const std::shared_ptr<const Scene>& scene) {
            if (!scene) return;
            Baked::Keep(kept.Rest(), scene);
            for (std::size_t i = 0; i < scene->textures.size(); ++i)
                Baked::Keep(kept.Image(i), std::shared_ptr<const StoredImage>(scene, &scene->textures[i]));
            // Last, so that the count is there only once every image is.
            Baked::Keep(kept.ImageCount(), std::make_shared<const std::size_t>(scene->textures.size()));
        }

        Result LoadUntil(const GameFiles::Call& call, const std::string& map, Limits limits, const std::function<bool()>& cancelled, GameFiles::LoadProgress* progress) {
            Result result;
#ifdef _WIN32
            // Compiled once a session, which takes about as long as reading a kept scene: started now, so that they are
            // there when the scene is.
            GameFiles::RunAsideFirst([] {
                try {
                    Effects();
                } catch (const std::exception&) {
                }
            });
#endif
            const KeptScene kept(map, limits);
            const Baked::Steady steady;
            try {
                if (auto known = FindKept(kept)) {
                    result.scene = std::move(known);
                    return result;
                }
                Loader loader(call, cancelled, progress, limits);
                result.scene = loader.Load(map);
                if (steady) Keep(kept, result.scene);
            } catch (const std::exception& problem) {
                result.scene = nullptr;
                result.error = problem.what();
            }
            return result;
        }

        class Service {
        public:
            void Request(const std::string& map, Limits limits) {
                std::scoped_lock lock(mutex_);
                if (wanted_ == map && wantedLimits_ == limits) return;
                wanted_ = map;
                wantedLimits_ = limits;
                done_.clear();
                result_ = {};
                auto progress = std::make_shared<GameFiles::LoadProgress>();
                result_.progress = progress;
                // Aside, as most of it is reading packages here, while the tool reads the champions meanwhile.
                GameFiles::RunAside([this, map, limits, progress] { Load(GameFiles::CallFromAside(), map, limits, *progress); });
            }
            Result Read() {
                std::scoped_lock lock(mutex_);
                return result_;
            }

            void Release() {
                std::scoped_lock lock(mutex_);
                wanted_.clear();
                done_.clear();
                GameFiles::FreeInBackground(std::move(result_.scene));
                result_ = {};
            }

        private:
            [[nodiscard]] bool Wanted(const std::string& map, Limits limits) {
                std::scoped_lock lock(mutex_);
                return wanted_ == map && wantedLimits_ == limits;
            }

            void Load(const GameFiles::Call& call, const std::string& map, Limits limits, GameFiles::LoadProgress& progress) {
                {
                    std::scoped_lock lock(mutex_);
                    if (wanted_ != map || wantedLimits_ != limits || (done_ == map && doneLimits_ == limits)) return;
                }
                const auto cancelled = [this, &map, limits] {
                    GameFiles::RestIfBusy();
                    return !Wanted(map, limits);
                };
                Result result = LoadUntil(call, map, limits, cancelled, &progress);
                std::scoped_lock lock(mutex_);
                if (wanted_ != map || wantedLimits_ != limits) return;
                result_.scene = std::move(result.scene);
                result_.error = std::move(result.error);
                done_ = map;
                doneLimits_ = limits;
            }

            std::mutex mutex_;
            std::string wanted_, done_;
            Limits wantedLimits_, doneLimits_;
            Result result_;
        };

        // Never destroyed: waiting jobs point at it.
        Service& Instance() {
            static Service* service = new Service;
            return *service;
        }

    } // namespace

    void Request(const std::string& map, Limits limits) {
        Instance().Request(map, limits);
    }

    Result Read() {
        return Instance().Read();
    }

    void Release() {
        Instance().Release();
    }

} // namespace MatchLedger::MapLook
