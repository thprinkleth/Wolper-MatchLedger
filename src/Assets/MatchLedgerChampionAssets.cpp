#include "Assets/MatchLedgerChampionAssetsInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Assets/MatchLedgerBaked.h"
#include "Assets/MatchLedgerChampionLook.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerGlb.h"
#include "Support/MatchLedgerReadersMutex.h"
#include "src/Game/ChampionNames.h"

namespace MatchLedger::ChampionAssets {
    namespace {
        using namespace Detail;

        // Where a mesh's materials are read: beside it, but for one whose package holds none of what it is dressed in.
        std::filesystem::path MaterialPackage(const Found& mesh) {
            const std::string* package = &mesh.package;
            if (std::none_of(mesh.dressedIn.begin(), mesh.dressedIn.end(), [&mesh](const auto& worn) { return worn.package == mesh.package; }))
                for (const auto& worn : mesh.dressedIn)
                    if (!worn.package.empty()) package = &worn.package;
            return std::filesystem::path(std::u8string(package->begin(), package->end()));
        }

        ChampionModel::ShadingOf ShadingFrom(const Found& mesh) {
            struct Instances {
                GamePackage::Package package;
                std::map<std::string, std::size_t> byPath;
                std::mutex mutex;
            };

            const auto instances = std::make_shared<Instances>();
            if (!instances->package.Open(MaterialPackage(mesh))) return {};
            const auto& exports = instances->package.exports;
            for (std::size_t i = 0; i < exports.size(); ++i)
                if (instances->package.ClassName(exports[i]).starts_with("materialinstance")) instances->byPath.emplace(Lower(instances->package.ObjectPath(exports[i])), i);
            return [instances](const std::string& material) {
                constexpr int DeepestChain = 8;
                ChampionModel::Shading shading;
                std::scoped_lock lock(instances->mutex);
                auto& package = instances->package;
                std::vector<PackageObjects::Material> chain;
                // The material the instances are of, when the chain reaches one: in this package or named from another.
                std::string root;
                const auto named = instances->byPath.find(Lower(material));
                for (std::size_t at = named == instances->byPath.end() ? package.exports.size() : named->second; at < package.exports.size() && chain.size() < DeepestChain;) {
                    if (!package.ClassName(package.exports[at]).starts_with("materialinstance")) {
                        root = package.exports[at].name;
                        break;
                    }
                    const auto data = package.ExportData(at);
                    auto read = data ? PackageObjects::ReadMaterial(package, package.exports[at], *data, true) : std::nullopt;
                    if (!read) break;
                    at = read->parent > 0 ? static_cast<std::size_t>(read->parent) - 1 : package.exports.size();
                    const auto imported = static_cast<std::size_t>(-(read->parent + 1));
                    if (read->parent < 0 && imported < package.imports.size()) root = package.imports[imported].name;
                    chain.push_back(std::move(*read));
                }
                root = Lower(root);
                shading.character = root == "mat_pc_master" || root == "mat_pc_master_masked";
                shading.secondMaster = root == "mat_pc_master_v2";
                if (!shading.character) return shading;
                // More than the lit side of skin gets can't be what this colour means in an instance's own variant of the material.
                constexpr float MostTransmission = 0.325f;
                float glow = 1;
                for (auto values = chain.rbegin(); values != chain.rend(); ++values) {
                    for (const auto& [name, value] : values->scalars) {
                        if (name == "spec power") shading.specularPower = value;
                        if (name == "spec power high") shading.specularPowerHigh = value;
                        if (name == "fx_glowramp") glow = value;
                    }
                    for (const auto& [name, value] : values->vectors) {
                        if (name == "emissive color") std::copy_n(value.begin(), 3, shading.emissive.begin());
                        if (name == "transmission color" && (std::max)({value[0], value[1], value[2]}) <= MostTransmission) std::copy_n(value.begin(), 3, shading.transmission.begin());
                        if (name == "rim") shading.rim = value;
                    }
                }
                for (float& channel : shading.emissive)
                    channel *= glow;
                return shading;
            };
        }

        // On the tool's thread, before the mesh is baked: what its materials take from the packages the game always has loaded.
        void FetchLookImports(const Call& call, const Found& mesh, const std::vector<std::uint8_t>& file, int materialQuality, const std::optional<ChampionModel::ShownOnDemand>& onDemand = std::nullopt) {
            if (file.empty()) return;
            auto materials = Glb::MaterialNames(file);
            if (onDemand)
                for (const auto& [slot, drawnIn] : onDemand->drawnIn)
                    if (!drawnIn.empty()) materials.push_back(drawnIn);
            ChampionLook::Fetch(call, MaterialPackage(mesh), materials, materialQuality);
        }

        // loadedEarlier is ChampionLook::Read's, a path as the tool gives it or none.
        ChampionModel::LookOf LookFrom(const Found& mesh, const Quality::TextureSizing& sizing, int materialQuality, bool skyLight, const std::string& loadedEarlier = {}) {
            return [path = MaterialPackage(mesh), earlier = std::filesystem::path(std::u8string(loadedEarlier.begin(), loadedEarlier.end())), sizing, materialQuality, skyLight](std::span<const std::string> materials) { return ChampionLook::Read(path, materials, sizing, materialQuality, skyLight, earlier); };
        }

        // The mesh file's own images are uncompressed, kept in memory beside the game's, and only drawn where the game's look
        // of a section can't be read: at the full texture size they took four times the game's memory and more.
        constexpr unsigned LargestMeshImage = 512, LargestHandMeshImage = 1024;

        std::vector<std::uint8_t> ReadMesh(const Call& call, const Found& mesh, int preferredLod, unsigned textureSize) {
            // Not every mesh has more than one level of detail.
            std::string error;
            const std::array<int, 2> levels = preferredLod == 0 ? std::array<int, 2>{0, ModestLevelOfDetail} : std::array<int, 2>{preferredLod, 0};
            const unsigned imageSize = (std::min)(textureSize, LargestMeshImage);
            for (const int level : levels) {
                auto reply = call("mesh.preview", {{"path", mesh.package}, {"index", mesh.index}, {"lod", level}, {"textures", true}, {"textureSize", static_cast<int>(imageSize)}, {"skin", true}, {"materials", MaterialsOf(mesh)}});
                if (reply.error.empty() && !reply.payloads.empty()) return std::move(reply.payloads[0]);
                error = reply.error;
            }
            throw std::runtime_error(error);
        }

        std::vector<std::uint8_t> ReadHandMesh(const Call& call, const Found& mesh, unsigned textureSize) {
            const unsigned imageSize = (std::min)(textureSize, LargestHandMeshImage);
            auto reply = call("mesh.preview", {{"path", mesh.package}, {"index", mesh.index}, {"lod", 0}, {"textures", true}, {"textureSize", static_cast<int>(imageSize)}, {"skin", true}, {"materials", MaterialsOf(mesh)}});
            if (!reply.error.empty()) throw std::runtime_error(reply.error);
            if (reply.payloads.empty()) throw std::runtime_error("The mesh came back empty.");
            return std::move(reply.payloads[0]);
        }

        // Against the visible mesh, not the game's skeleton: the exporter turns each joint its own
        // way per mesh, and some skeletons, like Moji's, rest in a different pose from the body.
        std::vector<std::uint8_t> ReadClips(const Call& call, const Found& set, const Found& mesh) {
            auto reply = call("anim.preview", {{"path", set.package}, {"index", set.index}, {"mesh", {{"path", mesh.package}, {"index", mesh.index}}}, {"all", true}, {"textures", false}});
            if (!reply.error.empty()) throw std::runtime_error(reply.error);
            if (reply.payloads.empty()) throw std::runtime_error("The clips came back empty.");
            return std::move(reply.payloads[0]);
        }

        // Whether the set holds a clip of this lowercase name.
        bool HoldsClip(PackageFile& file, const Found& set, std::string_view clip) {
            for (const int sequence : file.Inside(set.index, "animsequence"))
                if (const auto* object = file.At(sequence); object && Lower(file.NameIn(Field(object->properties, "sequencename"))) == clip) return true;
            return false;
        }

        // Strix's clips are named after the weapon he holds, his intro too.
        constexpr std::array<std::string_view, 2> MatchIntroClips = {"intro", "rifle_intro"};
        constexpr float MatchIntroIntoIdle = 0.5f;

        // Champion select applies a clip's scale keys as the clip plays past them, so until then the joint holds the last
        // key, as a clip played over and over would: Vatu's kunai shows as he raises it, keyed to 0 at the intro's start,
        // and Torvald's bare hand, keyed to full size until 3.56 s and then 0, never shows.
        void HoldLastKeyUntilPassed(std::vector<std::pair<float, float>>& keys) {
            if (keys.size() < 2) return;
            const float last = keys.back().second;
            std::erase_if(keys, [](const auto& key) { return key.first <= 0; });
            // A stepped key's hold of the value before it.
            if (keys.size() >= 2 && keys[0].first == keys[1].first) keys[0].second = last;
            keys.insert(keys.begin(), {0.0f, last});
        }

        std::vector<std::string> JointsOf(const MeshSockets& sockets) {
            std::vector<std::string> joints;
            for (const auto& [name, socket] : sockets)
                if (!socket.joint.empty() && std::find(joints.begin(), joints.end(), socket.joint) == joints.end()) joints.push_back(socket.joint);
            return joints;
        }

        // Joints no mesh hangs from that the trees' controls need: where on a weapon they keep its second hand
        // (ChampionMoves::ReachNames), and where its clips have a weapon (ChampionMoves::LockNames).
        constexpr std::array<std::string_view, 10> ControlTargets = {"secondhandik_bn", "secondhandik_sniper_bn", "secondhandik_pistol_bn", "prop1_sc", "prop2_sc", "prop1_wep_sc", "r_wep_base_sc", "gauntlethand_sc", "treat01_sc", "treat02_sc"};

        std::vector<std::string> UndrawnJoints(const MeshSockets& sockets) {
            std::vector<std::string> joints = JointsOf(sockets);
            joints.insert(joints.end(), ControlTargets.begin(), ControlTargets.end());
            return joints;
        }

        // What ReadClipEffects found, of the clips and sockets there are.
        std::vector<ClipEffect> Placeable(std::vector<std::pair<std::string, ClipEffect>> found, const ChampionModel::Clips& clips, const MeshSockets& sockets) {
            std::vector<ClipEffect> effects;
            for (auto& [name, effect] : found) {
                effect.clip = clips.Find(name);
                if (effect.clip >= 0 && sockets.contains(effect.effect.socket)) effects.push_back(std::move(effect));
            }
            return effects;
        }

        // An emote item is a device row whose owner clip set holds the dance: "emote" alone, or a lead-in and loops by
        // these names, the ones TgAnimBlendByEmote's children stand for and every emote set in the game uses.
        std::shared_ptr<const Emote> BakeEmote(std::vector<std::uint8_t> file, const Model& model, const TreeFacts& tree, std::vector<std::pair<std::string, ClipEffect>> clipEffects) {
            auto emote = std::make_shared<Emote>();
            emote->clips = ChampionModel::BakeClips(std::move(file), *model.body, model.weapon.get(), ChampionModel::Viewpoint::ThirdPerson, UndrawnJoints(model.sockets));
            const auto& clips = *emote->clips;
            emote->clipEffects = Placeable(std::move(clipEffects), clips, model.sockets);
            emote->scales = ChampionMoves::FindScales(clips, tree.scales);
            emote->movementTurn = ChampionMoves::FindMovementTurn(clips, tree.movementTurn);
            emote->parts = ChampionMoves::FindMovingParts(clips, tree.slots);
            const auto first = [&clips](std::initializer_list<std::string_view> names) {
                for (const auto name : names)
                    if (const int clip = clips.Find(name); clip >= 0) return clip;
                return -1;
            };

            emote->start = first({"emote_roaming_intro", "emote"});
            emote->loop = first({"emote_roaming_loop", "emote_loop"});
            emote->still = first({"emote_roaming_still", "emote_loop_still"});
            if (emote->start < 0 && emote->loop < 0) return nullptr;
            return emote;
        }

        // A device's shots as a pair of skins shows them, since skins swap some of their effects, and with the projectile
        // its script threw in place of its modes' own and the radius of that one's explosion, 0 for theirs.
        struct WeaponKey {
            int device = 0, skin = 0, weaponSkin = 0, projectile = 0;
            float radius = 0;
            auto operator<=>(const WeaponKey&) const = default;
            std::string Name() const {
                return "weapon " + std::to_string(device) + " " + std::to_string(skin) + " " + std::to_string(weaponSkin) + (projectile ? " " + std::to_string(projectile) + " " + std::to_string(radius) : std::string());
            }
        };

        // What a loading bar says while the tool reads each.
        constexpr const char* ReadingChampions = "Loading champions";
        constexpr const char* ReadingFirstPerson = "Loading first-person models";
        constexpr const char* ReadingWeapons = "Loading weapons";
        constexpr const char* ReadingAbilities = "Loading abilities";
        constexpr const char* ReadingDeployables = "Loading deployables";
        constexpr const char* ReadingEffects = "Loading effects";
        constexpr const char* ReadingEmotes = "Loading emotes";
        constexpr const char* ReadingMounts = "Loading mounts";

        // What Baked keeps of a model once its tree is read, without its bodies and clips: other looks share those, so
        // each is kept once, apart, and found again by the meshes named here.
        struct KeptModel {
            Model model;
            Found mesh;
            std::optional<Found> weapon;
            std::optional<Found> ultMesh;
            int tree = 0;
            int heldDevice = 0; // Whose shots are read with the model, 0 for none.
            int lod = 0;        // What the bodies were read at.
        };

        // As a model's: the arms and the held model are kept apart unless baked for this look alone.
        struct KeptHands {
            Hands hands;
            Found held;
            std::optional<Found> arms;
            bool ownArms = false;
            bool ownWeapon = false;
        };

        // As a model's, the rider's clips with it. `none` for a look with no mount to ride.
        struct KeptMount {
            Mount mount;
            Found mesh;
            Found set;
            bool none = false;
        };

        struct StatusLooks {
            StatusLook plain;
            std::map<int, StatusLook> bySkin; // By the id of a skin that swaps the effect for one of its own.
        };

        class Service {
        public:
            void Request(std::span<const Look> looks) {
                std::scoped_lock lock(mutex_);
                for (const auto& look : looks) {
                    Look key = Normal(look);
                    if (!entries_.try_emplace(key).second) continue;
                    GameFiles::Run([this, key = std::move(key), generation = generation_](const Call& call) { Load(call, key, generation); }, GameFiles::Priority::Normal, ReadingChampions);
                }
            }

            Loaded Read(const Look& look) {
                std::shared_lock lock(mutex_);
                const auto entry = entries_.find(Normal(look));
                return entry == entries_.end() ? Loaded{} : entry->second;
            }
            Counts Count() {
                std::scoped_lock lock(mutex_);
                Counts counts{entries_.size(), 0};
                for (const auto& [look, loaded] : entries_)
                    if (loaded.status != Status::Loading) ++counts.done;
                return counts;
            }

            void RequestWeapons(std::span<const int> devices, GameFiles::Priority priority) {
                std::vector<AbilityShots> plain;
                plain.reserve(devices.size());
                for (const int device : devices)
                    plain.push_back({device, {}});
                RequestWeapons(plain, priority, false);
            }

            // An ability device belongs to one champion, so the owner it was first asked with is its owner. Its shots are read
            // once for each pair of skins they are worn with.
            void RequestWeapons(std::span<const AbilityShots> devices, GameFiles::Priority priority, bool owned) {
                const auto settled = [&](const AbilityShots& each) {
                    const WeaponKey weapon{each.device, each.owner.skin, each.owner.weaponSkin};
                    return IsRead(weapons_, weapon) && (priority == GameFiles::Priority::Idle || !weaponsAhead_.contains(weapon));
                };
                if (AllOf(devices, settled)) return;
                std::scoped_lock lock(mutex_);
                for (const auto& [device, owner] : devices) {
                    const WeaponKey weapon{device, owner.skin, owner.weaponSkin};
                    const auto [entry, added] = weapons_.try_emplace(weapon);
                    if (added) {
                        if (priority == GameFiles::Priority::Idle) weaponsAhead_.insert(weapon);
                        Post(weapon.Name(), [this, weapon, generation = generation_, owner = owned ? std::optional(owner) : std::nullopt](const Call& call) { LoadWeapon(call, weapon, generation, owner); }, priority, ReadingWeapons);
                        continue;
                    }
                    const bool wasAhead = priority != GameFiles::Priority::Idle && weaponsAhead_.erase(weapon);
                    if (!entry->second) {
                        BringForward(weapon.Name(), priority);
                    } else if (wasAhead) {
                        // Already read: its effects, which wait for an idle tool too, come forward instead.
                        for (const auto& mode : *entry->second)
                            RequestEffectsOf(mode, GameFiles::Priority::Normal);
                    }
                }
            }

            std::shared_ptr<const ShotStyle> ReadShot(int device, int mode, const Look& shooter, int projectile, float radius) {
                static const auto unknown = std::make_shared<const ShotStyle>();
                static const auto none = std::make_shared<const ShotStyle>(ShotStyle{ShotKind::None});
                const WeaponKey key{device, shooter.skin, shooter.weaponSkin, projectile, radius};
                {
                    std::shared_lock lock(mutex_);
                    if (const auto weapon = weapons_.find(key); weapon != weapons_.end()) {
                        const auto& modes = weapon->second;
                        if (!modes) return unknown;
                        return mode >= 0 && mode < static_cast<int>(modes->size()) ? std::shared_ptr<const ShotStyle>(modes, &(*modes)[static_cast<std::size_t>(mode)]) : none;
                    }
                }
                if (projectile) {
                    std::scoped_lock lock(mutex_);
                    if (weapons_.try_emplace(key).second) Post(key.Name(), [this, key, generation = generation_](const Call& call) { LoadWeapon(call, key, generation); }, GameFiles::Priority::Urgent, ReadingWeapons);
                }
                return unknown;
            }

            FireMode ReadFireMode(int id) {
                {
                    std::shared_lock lock(mutex_);
                    if (const auto known = fireModes_.find(id); known != fireModes_.end()) return known->second;
                }
                std::scoped_lock lock(mutex_);
                const auto [entry, added] = fireModes_.try_emplace(id);
                if (added)
                    GameFiles::Run(
                        [this, id, generation = generation_](const Call& call) {
                            if (!Current(generation)) return;
                            const auto mode = Baked::Kept<FireMode>(Baked::Key("fire mode", id), [&](FireMode& read) {
                                try {
                                    read = FindFireMode(call, id);
                                } catch (const std::exception&) {
                                }
                                read.known = true;
                            });
                            std::scoped_lock lock(mutex_);
                            if (generation == generation_) fireModes_[id] = *mode;
                        },
                        GameFiles::Priority::Urgent, ReadingWeapons);
                return entry->second;
            }

            std::shared_ptr<const ProjectileMesh> ReadProjectile(int projectile, int assembly) {
                std::shared_lock lock(mutex_);
                const auto found = projectiles_.find({projectile, assembly});
                return found == projectiles_.end() ? nullptr : found->second;
            }

            std::shared_ptr<const ProjectileMesh> ReadChain(int assembly) {
                std::shared_lock lock(mutex_);
                const auto found = chains_.find(assembly);
                return found == chains_.end() ? nullptr : found->second;
            }

            void RequestPieces(std::span<const WornPiece> pieces, bool pets, GameFiles::Priority priority) {
                auto& known = pets ? pets_ : deployables_;
                if (AllOf(pieces, [&known](const WornPiece& piece) { return piece.id <= 0 || IsRead(known, piece); })) return;
                std::scoped_lock lock(mutex_);
                for (const WornPiece& piece : pieces) {
                    if (piece.id <= 0) continue;
                    const auto [entry, added] = known.try_emplace(piece);
                    if (entry->second) continue;
                    const std::string key = (pets ? "pet " : "deployable ") + std::to_string(piece.id) + " " + std::to_string(piece.skin) + " " + std::to_string(piece.weaponSkin);
                    if (added) {
                        Post(key, [this, piece, pets, generation = generation_](const Call& call) { LoadPiece(call, piece, pets, generation); }, priority, ReadingDeployables);
                    } else {
                        BringForward(key, priority);
                    }
                }
            }

            std::shared_ptr<const PieceLook> ReadPiece(const WornPiece& piece, bool pets) {
                std::shared_lock lock(mutex_);
                const auto& known = pets ? pets_ : deployables_;
                const auto found = known.find(piece);
                return found == known.end() ? nullptr : found->second;
            }

            void RequestWallPillar(int assembly, int skin, GameFiles::Priority priority) {
                std::scoped_lock lock(mutex_);
                const std::string key = "wall pillar " + std::to_string(assembly) + " " + std::to_string(skin);
                if (!wallPillars_.try_emplace({assembly, skin}).second) return BringForward(key, priority);
                Post(key, [this, assembly, skin, generation = generation_](const Call& call) { LoadWallPillar(call, assembly, skin, generation); }, priority, ReadingDeployables);
            }

            std::shared_ptr<const WallPillar> ReadWallPillar(int assembly, int skin) {
                std::shared_lock lock(mutex_);
                const auto found = wallPillars_.find({assembly, skin});
                return found == wallPillars_.end() ? nullptr : found->second;
            }

            void RequestHands(const Look& look, GameFiles::Priority priority) {
                if (ReadHands(look).hands) return;
                std::scoped_lock lock(mutex_);
                Look normal = Normal(look);
                const auto [known, added] = hands_.try_emplace(normal);
                if (known->second.hands) return;
                const std::string key = "hands " + Text(normal);
                if (!added) return BringForward(key, priority);
                Post(key, [this, normal = std::move(normal), generation = generation_](const Call& call) { LoadHands(call, normal, generation); }, priority, ReadingFirstPerson);
            }

            LoadedHands ReadHands(const Look& look) {
                std::shared_lock lock(mutex_);
                const auto entry = hands_.find(Normal(look));
                return entry == hands_.end() ? LoadedHands{} : entry->second;
            }

            void RequestAbilityEffects(const Look& look, GameFiles::Priority priority) {
                if (ReadAbilityEffects(look)) return;
                std::scoped_lock lock(mutex_);
                Look normal = Normal(look);
                const auto [known, added] = abilityEffects_.try_emplace(normal);
                if (known->second) return;
                const std::string key = "ability effects " + Text(normal);
                if (!added) return BringForward(key, priority);
                Post(key, [this, normal = std::move(normal), generation = generation_](const Call& call) { LoadAbilityEffects(call, normal, generation); }, priority, ReadingAbilities);
            }

            std::shared_ptr<const AbilityEffects> ReadAbilityEffects(const Look& look) {
                std::shared_lock lock(mutex_);
                const auto found = abilityEffects_.find(Normal(look));
                return found == abilityEffects_.end() ? nullptr : found->second;
            }

            void RequestDeviceViews(std::span<const int> devices, GameFiles::Priority priority) {
                if (AllOf(devices, [this](int device) { return device <= 0 || IsRead(views_, device); })) return;
                std::scoped_lock lock(mutex_);
                for (const int device : devices) {
                    if (device <= 0) continue;
                    const auto [known, added] = views_.try_emplace(device);
                    if (known->second) continue;
                    const std::string key = "device view " + std::to_string(device);
                    if (!added) {
                        BringForward(key, priority);
                        continue;
                    }
                    Post(
                        key,
                        [this, device, generation = generation_](const Call& call) {
                            if (!Current(generation)) return;
                            const auto view = Baked::Kept<DeviceView>(Baked::Key("device view", device), [&](DeviceView& read) {
                                try {
                                    read = ReadViewOfDevice(call, device, [&](const std::string& formClass) {
                                        const auto* scripts = Scripts(call);
                                        return scripts ? ReadScriptedFieldOfView(call, TgGamePackage(), *scripts, formClass) : std::nullopt;
                                    });
                                } catch (const std::exception&) {
                                    read.known = true;
                                }
                            });
                            std::scoped_lock lock(mutex_);
                            if (generation == generation_) views_[device] = view;
                        },
                        priority, ReadingWeapons);
                }
            }

            std::shared_ptr<const DeviceView> ReadDeviceView(int device) {
                static const auto unknown = std::make_shared<const DeviceView>();
                std::shared_lock lock(mutex_);
                const auto view = views_.find(device);
                return view == views_.end() || !view->second ? unknown : view->second;
            }

            void RequestStatusLooks(std::span<const int> groups, GameFiles::Priority priority) {
                if (AllOf(groups, [this](int group) { return group <= 0 || IsRead(statusLooks_, group); })) return;
                std::scoped_lock lock(mutex_);
                for (const int group : groups) {
                    if (group <= 0) continue;
                    const auto [look, added] = statusLooks_.try_emplace(group);
                    if (look->second) continue;
                    const std::string key = "status look " + std::to_string(group);
                    if (!added) {
                        BringForward(key, priority);
                        continue;
                    }
                    Post(
                        key,
                        [this, group, generation = generation_](const Call& call) {
                            if (!Current(generation)) return;
                            const auto look = Baked::Kept<StatusLooks>(Baked::Key("status look", group), [&](StatusLooks& read) {
                                try {
                                    read = ReadStatusLooksOf(call, group);
                                } catch (const std::exception&) {
                                }
                                read.plain.known = true;
                            });
                            std::scoped_lock lock(mutex_);
                            if (generation == generation_) statusLooks_[group] = look;
                        },
                        priority, ReadingEffects);
                }
            }

            // With mutex_ held. Null until read.
            std::shared_ptr<const StatusLooks> LooksOfStatus(int group) const {
                const auto found = statusLooks_.find(group);
                return found == statusLooks_.end() ? nullptr : found->second;
            }

            // Null once released.
            std::shared_ptr<const StatusLooks> SizedLooks(int group, float characterSize) {
                std::scoped_lock lock(mutex_);
                const auto looks = LooksOfStatus(group);
                if (!looks) return nullptr;
                auto& sized = sizedStatusLooks_[{group, characterSize}];
                if (!sized) {
                    const auto resized = std::make_shared<StatusLooks>(*looks);
                    const Effects::Parameter size{"charactersize", characterSize};
                    const auto resize = [&size](StatusLook& look) {
                        for (auto& system : look.systems)
                            system.placed.system = Effects::Intern(system.name, {&size, 1});
                    };
                    resize(resized->plain);
                    for (auto& [skin, look] : resized->bySkin)
                        resize(look);
                    sized = resized;
                }
                return sized;
            }

            std::shared_ptr<const StatusLook> ReadStatusLook(int group, float characterSize, const Look& causer) {
                static const auto unknown = std::make_shared<const StatusLook>();
                std::shared_ptr<const StatusLooks> looks;
                {
                    std::shared_lock lock(mutex_);
                    looks = LooksOfStatus(group);
                    if (!looks) return unknown;
                    if (characterSize != 1) {
                        const auto sized = sizedStatusLooks_.find({group, characterSize});
                        looks = sized == sizedStatusLooks_.end() ? nullptr : sized->second;
                    }
                }
                if (!looks) looks = SizedLooks(group, characterSize);
                if (!looks) return unknown;
                for (const int skin : {causer.weaponSkin, causer.skin})
                    if (const auto swapped = looks->bySkin.find(skin); skin > 0 && swapped != looks->bySkin.end()) return {looks, &swapped->second};
                return {looks, &looks->plain};
            }

            bool SeenThroughWalls(int group) {
                std::shared_lock lock(mutex_);
                const auto looks = LooksOfStatus(group);
                return looks && looks->plain.seenThroughWalls;
            }

            bool ForcesThirdPerson(int group) {
                std::shared_lock lock(mutex_);
                const auto looks = LooksOfStatus(group);
                return looks && looks->plain.forcesThirdPerson;
            }

            StatusKind KindOfStatus(int group) {
                std::shared_lock lock(mutex_);
                const auto looks = LooksOfStatus(group);
                return looks ? StatusKind{looks->plain.behavior, looks->plain.cutsHealing, looks->plain.locks, looks->plain.resistsControl} : StatusKind{};
            }

            void RequestOverlay(const std::string& material) {
                {
                    std::shared_lock lock(mutex_);
                    if (overlays_.contains(material)) return;
                }
                std::scoped_lock lock(mutex_);
                AskOverlay(material);
            }

            // With mutex_ held.
            void AskOverlay(const std::string& material) {
                if (material.empty() || !overlays_.try_emplace(material).second) return;
                GameFiles::Run(
                    [this, material, generation = generation_, sizing = limits_.overlays, quality = limits_.materialQuality, skyLight = limits_.skyLight](const Call& call) {
                        if (!Current(generation)) return;
                        const auto look = Baked::Kept<OverlayLook>(Baked::Key("overlay", material, sizing, quality, skyLight), [&](OverlayLook& read) {
                            try {
                                read = ReadOverlayOf(call, material, sizing, quality, skyLight);
                            } catch (const std::exception&) {
                            }
                            read.known = true;
                        });
                        std::scoped_lock lock(mutex_);
                        if (generation == generation_) overlays_[material] = *look;
                    },
                    GameFiles::Priority::Normal, ReadingEffects);
            }

            // Those the clips of what is ready put in place of its own, some for less than a second, so ahead of the first such
            // clip. With mutex_ held.
            void AskInstead(const std::vector<ClipSetting>& settings) {
                for (const ClipSetting& setting : settings)
                    AskOverlay(setting.instead);
            }

            OverlayLook ReadOverlay(const std::string& material) {
                std::shared_lock lock(mutex_);
                const auto look = overlays_.find(material);
                return look == overlays_.end() ? OverlayLook{} : look->second;
            }

            // The game's shader for the material on a skinned mesh, from the package that holds it, and the colour it glows in.
            static OverlayLook ReadOverlayOf(const Call& call, const std::string& material, const Quality::TextureSizing& sizing, int materialQuality, bool skyLight) {
                OverlayLook look;
                std::optional<Found> found;
                for (const char* objectClass : {"MaterialInstanceConstant", "MaterialInstanceTimeVarying", "Material"})
                    if (!found) found = FindObject(call, material, objectClass);
                if (!found) return look;
                const std::filesystem::path package(std::u8string(found->package.begin(), found->package.end()));
                const std::string names[] = {material};
                ChampionLook::Fetch(call, package, names, materialQuality);
                look.look = ChampionLook::Read(package, names, sizing, materialQuality, skyLight);
                const auto values = ChampionLook::ValuesOf(package, material);
                // The parameter its colour is in, by the names the game's effect materials use for it, else any colour or glow.
                std::vector<std::string> colorNames{"diffuseglow", "bodycolor", "glowcolor", "fresnel_color", "emissivecolor", "color"};
                for (const auto& [name, value] : values.vectors)
                    if (name.find("color") != std::string::npos || name.find("glow") != std::string::npos) colorNames.push_back(name);
                for (const std::string& name : colorNames) {
                    const auto vector = values.vectors.find(name);
                    if (vector == values.vectors.end()) continue;
                    const float brightest = (std::max)({vector->second[0], vector->second[1], vector->second[2]});
                    if (!(brightest > 0)) continue;
                    // As bright as the brightest part of a glow can show in the 8-bit picture, whatever the material's scale.
                    constexpr float Brightest = 2;
                    for (int channel = 0; channel < 3; ++channel)
                        look.glow[static_cast<std::size_t>(channel)] = (std::max)(vector->second[static_cast<std::size_t>(channel)], 0.0f) * Brightest / (std::max)(brightest, 1.0f);
                    break;
                }
                return look;
            }

            void RequestCameraShakes() {
                std::scoped_lock lock(mutex_);
                if (shakesAsked_) return;
                shakesAsked_ = true;
                GameFiles::Run(
                    [this, generation = generation_](const Call& call) {
                        if (!Current(generation)) return;
                        auto shakes = Baked::Kept<CameraShakes>(Baked::Key("camera shakes"), [&](CameraShakes& read) {
                            try {
                                read = ReadCameraShakesOf(call);
                            } catch (const std::exception&) {
                            }
                        });
                        std::scoped_lock lock(mutex_);
                        if (generation == generation_) shakes_ = std::move(shakes);
                    },
                    GameFiles::Priority::Normal, ReadingEffects);
            }

            std::shared_ptr<const CameraShakes> ReadCameraShakes() {
                std::shared_lock lock(mutex_);
                return shakes_;
            }

            void RequestEmote(const Look& look, int emote, GameFiles::Priority priority) {
                if (emote <= 0 || ReadEmote(look, emote)) return;
                std::scoped_lock lock(mutex_);
                Look normal = Normal(look);
                const auto entry = entries_.find(normal);
                if (entry == entries_.end() || !entry->second.model || !wornBodies_.contains(normal)) return;
                const auto [known, added] = emotes_.try_emplace({normal, emote});
                if (known->second) return;
                const std::string key = "emote " + Text(normal) + " " + std::to_string(emote);
                if (!added) return BringForward(key, priority);
                Post(key, [this, normal = std::move(normal), emote, generation = generation_](const Call& call) { LoadEmote(call, normal, emote, generation); }, priority, ReadingEmotes);
            }

            std::shared_ptr<const Emote> ReadEmote(const Look& look, int emote) {
                std::shared_lock lock(mutex_);
                const auto found = emotes_.find({Normal(look), emote});
                return found == emotes_.end() ? nullptr : found->second;
            }

            void RequestMatchIntro(const Look& look, GameFiles::Priority priority) {
                std::scoped_lock lock(mutex_);
                Look normal = Normal(look);
                const auto entry = entries_.find(normal);
                if (entry == entries_.end() || !entry->second.model || !wornBodies_.contains(normal)) return;
                const std::string key = "match intro " + Text(normal);
                if (!matchIntros_.try_emplace(normal).second) return BringForward(key, priority);
                Post(key, [this, normal = std::move(normal), generation = generation_](const Call& call) { LoadMatchIntro(call, normal, generation); }, priority, ReadingEmotes);
            }

            MatchIntro ReadMatchIntro(const Look& look) {
                std::scoped_lock lock(mutex_);
                const auto found = matchIntros_.find(Normal(look));
                return found == matchIntros_.end() ? MatchIntro{} : found->second;
            }

            void RequestMount(const Look& look, int mountSkin, GameFiles::Priority priority) {
                if (ReadMount(look, mountSkin)) return;
                std::scoped_lock lock(mutex_);
                Look normal = Normal(look);
                const auto entry = entries_.find(normal);
                if (entry == entries_.end() || !entry->second.model || !wornBodies_.contains(normal)) return;
                const auto [known, added] = mounts_.try_emplace({normal, mountSkin});
                if (known->second) return;
                const std::string key = "mount " + Text(normal) + " " + std::to_string(mountSkin);
                if (!added) return BringForward(key, priority);
                Post(key, [this, normal = std::move(normal), mountSkin, generation = generation_](const Call& call) { LoadMount(call, normal, mountSkin, generation); }, priority, ReadingMounts);
            }

            std::shared_ptr<const Mount> ReadMount(const Look& look, int mountSkin) {
                std::shared_lock lock(mutex_);
                const auto found = mounts_.find({Normal(look), mountSkin});
                return found == mounts_.end() ? nullptr : found->second;
            }

            bool SetLimits(const Limits& limits) {
                std::scoped_lock lock(mutex_);
                return std::exchange(limits_, limits) != limits;
            }

            void Release() {
                struct Retired {
                    decltype(entries_) entries;
                    decltype(bodies_) bodies;
                    decltype(clips_) clips;
                    decltype(weapons_) weapons;
                    decltype(readAhead_) readAhead;
                    decltype(hands_) hands;
                    decltype(abilityEffects_) abilityEffects;
                    decltype(statusLooks_) statusLooks;
                    decltype(sizedStatusLooks_) sizedStatusLooks;
                    decltype(overlays_) overlays;
                    decltype(handBodies_) handBodies;
                    decltype(handClips_) handClips;
                    decltype(views_) views;
                    decltype(trees_) trees;
                    decltype(meshSockets_) meshSockets;
                    decltype(engineAxes_) engineAxes;
                    decltype(exportedAxes_) exportedAxes;
                    decltype(projectiles_) projectiles;
                    decltype(chains_) chains;
                    decltype(wornBodies_) wornBodies;
                    decltype(emotes_) emotes;
                    decltype(matchIntros_) matchIntros;
                    decltype(deployables_) deployables;
                    decltype(pets_) pets;
                    decltype(wallPillars_) wallPillars;
                    decltype(mounts_) mounts;
                    decltype(mountClips_) mountClips;
                    decltype(riderClips_) riderClips;
                };
                auto retired = std::make_shared<Retired>();
                {
                    std::scoped_lock lock(mutex_);
                    ++generation_;
                    retired->entries.swap(entries_);
                    retired->bodies.swap(bodies_);
                    retired->clips.swap(clips_);
                    retired->weapons.swap(weapons_);
                    retired->readAhead.swap(readAhead_);
                    retired->hands.swap(hands_);
                    retired->abilityEffects.swap(abilityEffects_);
                    retired->statusLooks.swap(statusLooks_);
                    retired->sizedStatusLooks.swap(sizedStatusLooks_);
                    retired->overlays.swap(overlays_);
                    shakesAsked_ = false;
                    shakes_.reset();
                    retired->handBodies.swap(handBodies_);
                    retired->handClips.swap(handClips_);
                    retired->views.swap(views_);
                    fireModes_.clear();
                    weaponsAhead_.clear();
                    {
                        std::scoped_lock reads(readsMutex_);
                        retired->trees.swap(trees_);
                        retired->meshSockets.swap(meshSockets_);
                        retired->engineAxes.swap(engineAxes_);
                        retired->exportedAxes.swap(exportedAxes_);
                    }
                    retired->projectiles.swap(projectiles_);
                    retired->chains.swap(chains_);
                    retired->wornBodies.swap(wornBodies_);
                    retired->emotes.swap(emotes_);
                    retired->matchIntros.swap(matchIntros_);
                    retired->deployables.swap(deployables_);
                    retired->pets.swap(pets_);
                    retired->wallPillars.swap(wallPillars_);
                    retired->mounts.swap(mounts_);
                    retired->mountClips.swap(mountClips_);
                    retired->riderClips.swap(riderClips_);
                }
                GameFiles::FreeInBackground(std::move(retired));
            }

        private:
            // Every picture asks for all it shows, most of it read long ago. That is told with the lock only shared, as an ask
            // that takes it alone holds up every thread at work on the picture.
            template<typename Asked, typename Settled>
            bool AllOf(std::span<const Asked> asked, const Settled& settled) {
                std::shared_lock lock(mutex_);
                return std::ranges::all_of(asked, settled);
            }

            template<typename Key, typename Part>
            static bool IsRead(const std::map<Key, std::shared_ptr<const Part>>& known, const Key& key) {
                const auto found = known.find(key);
                return found != known.end() && found->second;
            }

            static Look Normal(const Look& look) {
                if (look.champion == AssemblyMarker) return look;
                return look.profile > 0 ? Look{look.profile, look.skin, look.weaponSkin, {}, look.lobby, look.inPieces} : Look{0, 0, 0, look.champion, look.lobby};
            }

            static std::string Text(const Look& look) {
                return std::to_string(look.profile) + " " + std::to_string(look.skin) + " " + std::to_string(look.weaponSkin) + " " + look.champion + (look.lobby ? " lobby" : "") + (look.inPieces ? " in pieces" : "");
            }

            // A job's key in GameFiles, which outlives a Release while it waits.
            std::string Keyed(const std::string& key) const {
                return std::to_string(generation_) + " " + key;
            }

            // Under mutex_: a read asked for the first time. One read ahead of need waits for an idle tool until BringForward.
            void Post(const std::string& key, GameFiles::Job job, GameFiles::Priority priority, const char* reading) {
                if (priority != GameFiles::Priority::Idle) return GameFiles::Run(std::move(job), priority, reading);
                readAhead_.insert(Keyed(key));
                GameFiles::Run(std::move(job), priority, reading, Keyed(key));
            }

            // Under mutex_: asked for again, which brings a read still waiting to be read ahead of need forward to this priority.
            void BringForward(const std::string& key, GameFiles::Priority priority) {
                if (priority != GameFiles::Priority::Idle && readAhead_.erase(Keyed(key))) GameFiles::Promote(Keyed(key), priority);
            }

            bool Current(unsigned generation) {
                std::scoped_lock lock(mutex_);
                return generation == generation_;
            }
            Limits CurrentLimits() {
                std::scoped_lock lock(mutex_);
                return limits_;
            }

            // A model's files as the tool gives them. A part another look has already baked comes with no file.
            struct ModelFiles {
                std::shared_ptr<Model> model;
                Found mesh;
                std::optional<Found> weapon, ultMesh, ultSet;
                std::vector<std::uint8_t> body, held, clips, ultBody, ultClips, ride;
                std::vector<ChampionMoves::ScaleNames> ultScales;
                TreeJob tree;
                Limits limits;
                bool resting = false; // A body with no clips to read, which stands at rest.
                // A deployable's assembly, whose materials can be named for first person (Mal'Damba's serpent wears its weapon's).
                bool assembly = false;
                // An assembly's, as ReadArrival, ReadFacedPlace and ReadClipSettings give them.
                std::string arrival;
                std::optional<FacedPlace> faced;
                std::vector<std::pair<std::string, ClipSettingNames>> clipSettings;
                std::pair<std::string, std::string> lobbyClips; // A lobby look's, as ReadLobbyClips gives them.
                // A lobby look's: the packages of the body and the weapon worn in a match, where a mod changed them.
                std::string matchBody;
                std::string matchWeapon;
                int heldDevice = 0; // As KeptModel's.
                std::string kept;   // The model's key in Baked.
                Baked::Steady steady;
            };

            // What hands a model to Baked once nothing more is to be read for it.
            struct ModelKeep {
                std::string kept;
                std::shared_ptr<KeptModel> record;
                Baked::Steady steady;
            };

            static std::string BodyKept(const Found& mesh, const Limits& limits) {
                return Baked::Key("body", mesh, limits.lod, limits.textures, limits.materialQuality, limits.skyLight);
            }

            static std::string ClipsKept(const Found& mesh, const std::optional<Found>& weapon, const Limits& limits) {
                return Baked::Key("clips", mesh, weapon, limits.lod, ControlTargets);
            }

            void Load(const Call& call, const Look& look, unsigned generation, bool forceModestLod = false) {
                if (!Current(generation)) return;
                Limits limits = CurrentLimits();
                const std::string kept = Baked::Key("model", look, limits);
                if (LoadKeptModel(call, look, generation, kept, limits)) return;
                if (forceModestLod) limits.lod = ModestLevelOfDetail;
                const Baked::Steady steady;
                try {
                    // Baking takes about as long as reading, so the tool goes on to the next model meanwhile.
                    auto files = std::make_shared<ModelFiles>(ReadModelFiles(call, look, generation, limits));
                    files->limits = limits;
                    files->kept = kept;
                    files->steady = steady;
                    FetchLookImports(call, files->mesh, files->body, limits.materialQuality);
                    if (files->weapon) FetchLookImports(call, *files->weapon, files->held, limits.materialQuality);
                    if (files->ultMesh) FetchLookImports(call, *files->ultMesh, files->ultBody, limits.materialQuality);
                    GameFiles::RunAside([this, look, generation, files] { Bake(look, generation, *files); });
                } catch (const std::exception& failure) {
                    Publish(look, generation, {Status::Failed, nullptr, failure.what()}, {});
                }
            }

            // A model Baked keeps, put together with the bodies and clips kept apart from it. False when any of it is missing.
            bool LoadKeptModel(const Call& call, const Look& look, unsigned generation, const std::string& kept, Limits limits) {
                const auto known = Baked::Find<KeptModel>(kept);
                if (!known) return false;
                limits.lod = known->lod;
                Model& model = known->model;
                model.body = Known(bodies_, known->mesh, generation, BodyKept(known->mesh, limits));
                if (known->weapon) model.weapon = Known(bodies_, *known->weapon, generation, BodyKept(*known->weapon, limits));
                model.clips = Known(clips_, std::pair(known->mesh, known->weapon), generation, ClipsKept(known->mesh, known->weapon, limits));
                if (!model.body || !model.clips || (known->weapon && !model.weapon)) return false;
                if (model.ultimateForm) {
                    if (!known->ultMesh) return false;
                    model.ultimateForm->body = Known(bodies_, *known->ultMesh, generation, BodyKept(*known->ultMesh, limits));
                    model.ultimateForm->clips = Known(clips_, std::pair(*known->ultMesh, std::optional<Found>{}), generation, ClipsKept(*known->ultMesh, std::nullopt, limits));
                    if (!model.ultimateForm->body || !model.ultimateForm->clips) return false;
                }
                {
                    std::scoped_lock lock(mutex_);
                    if (generation != generation_) return true;
                    wornBodies_[look] = {known->mesh, known->tree};
                    AskInstead(model.clipSettings);
                    entries_[look] = {Status::Ready, std::shared_ptr<const Model>(known, &model), {}};
                }
                LoadHeldWeapon(call, known->heldDevice, look, generation);
                return true;
            }

            // The model as it is shown from now on, handed to Baked without what is kept apart.
            static void KeepModel(const ModelKeep& keep, const Model& model) {
                if (!keep.record || !keep.steady) return;
                KeptModel& record = *keep.record;
                record.model = model;
                record.model.body = nullptr;
                record.model.weapon = nullptr;
                record.model.clips = nullptr;
                if (record.model.ultimateForm) record.model.ultimateForm->body = nullptr;
                if (record.model.ultimateForm) record.model.ultimateForm->clips = nullptr;
                Baked::Keep<KeptModel>(keep.kept, keep.record);
            }

            void Bake(const Look& look, unsigned generation, ModelFiles& files) {
                if (!Current(generation)) return;
                Loaded loaded;
                try {
                    Model& model = *files.model;
                    const Quality::TextureSizing& imageSize = files.limits.textures;
                    const int quality = files.limits.materialQuality;
                    const bool skyLight = files.limits.skyLight;
                    model.body = Shared(bodies_, files.mesh, generation, BodyKept(files.mesh, files.limits), files.steady, [&] { return ChampionModel::BakeMesh(std::move(files.body), files.assembly ? ChampionModel::MeshKind::Weapon : ChampionModel::MeshKind::Body, ShadingFrom(files.mesh), LookFrom(files.mesh, imageSize, quality, skyLight, files.matchBody), EngineAxesOf(files.mesh)); });
                    try {
                        if (files.weapon) model.weapon = Shared(bodies_, *files.weapon, generation, BodyKept(*files.weapon, files.limits), files.steady, [&] { return ChampionModel::BakeMesh(std::move(files.held), ChampionModel::MeshKind::Weapon, ShadingFrom(*files.weapon), LookFrom(*files.weapon, imageSize, quality, skyLight, files.matchWeapon), EngineAxesOf(*files.weapon)); });
                    } catch (const std::exception&) {
                        files.weapon.reset();
                    }
                    const std::vector<std::string> undrawn = UndrawnJoints(model.sockets);
                    const auto bakeClips = [&](bool lastTry) {
                        return Shared(clips_, std::pair(files.mesh, files.weapon), generation, ClipsKept(files.mesh, files.weapon, files.limits), files.steady, [&] { return files.resting ? ChampionModel::RestClips(*model.body) : ChampionModel::BakeClips(lastTry ? std::move(files.clips) : files.clips, *model.body, model.weapon.get(), ChampionModel::Viewpoint::ThirdPerson, undrawn); });
                    };
                    try {
                        model.clips = bakeClips(!model.weapon);
                    } catch (const std::exception&) {
                        if (!model.weapon) throw;
                        // Whatever was wrong, the champion still gets a body.
                        model.weapon = nullptr;
                        files.weapon.reset();
                        model.clips = bakeClips(true);
                    }
                    if (files.ultMesh && files.ultSet) {
                        try {
                            Model::UltimateForm ult;
                            ult.body = Shared(bodies_, *files.ultMesh, generation, BodyKept(*files.ultMesh, files.limits), files.steady, [&] { return ChampionModel::BakeMesh(std::move(files.ultBody), ChampionModel::MeshKind::Body, ShadingFrom(*files.ultMesh), LookFrom(*files.ultMesh, imageSize, quality, skyLight)); });
                            ult.clips = Shared(clips_, std::pair(*files.ultMesh, std::optional<Found>{}), generation, ClipsKept(*files.ultMesh, std::nullopt, files.limits), files.steady, [&] { return ChampionModel::BakeClips(std::move(files.ultClips), *ult.body, nullptr, ChampionModel::Viewpoint::ThirdPerson); });
                            ult.intro = ult.clips->Find("intro");
                            ult.loop = ult.clips->Find("run_f");
                            ult.scales = ChampionMoves::FindScales(*ult.clips, files.ultScales);
                            if (ult.loop >= 0) model.ultimateForm = std::move(ult);
                        } catch (const std::exception&) {
                        }
                    }
                    try {
                        model.ultimateRide = BakePieceMesh(std::move(files.ride), {}, true);
                    } catch (const std::exception&) {
                        model.ultimateRide = nullptr;
                    }
                    model.moves = ChampionMoves::Find(*model.clips, {});
                    if (!files.arrival.empty()) model.moves.tree.introduction = model.clips->Find(files.arrival);
                    const int faced = files.faced ? model.clips->FindJoint(files.faced->joint) : -1;
                    if (faced >= 0 && model.clips->parents[static_cast<std::size_t>(faced)] < 0) model.faces = files.faced->place;
                    model.clipSettings = FindClipSettings(*model.clips, files.clipSettings, model.body.get(), nullptr);
                    if (!files.lobbyClips.first.empty()) {
                        model.lobbyIntro = model.clips->Find(files.lobbyClips.first);
                        model.lobbyRest = model.clips->Find(files.lobbyClips.second);
                    }
                    loaded = {Status::Ready, files.model, {}};
                } catch (const std::exception& failure) {
                    if (files.limits.lod == 0 && std::string_view(failure.what()) == "joints" && Current(generation)) {
                        GameFiles::Run([this, look, generation](const Call& call) { Load(call, look, generation, true); }, GameFiles::Priority::Normal, ReadingChampions);
                        return;
                    }
                    loaded = {Status::Failed, nullptr, failure.what()};
                }
                ModelKeep keep{files.kept, nullptr, files.steady};
                if (loaded.model) keep.record = std::make_shared<KeptModel>(KeptModel{{}, files.mesh, files.weapon, files.ultMesh, files.tree.tree, files.heldDevice, files.limits.lod});
                Publish(look, generation, std::move(loaded), files.tree, files.mesh, std::move(keep));
            }

            void Publish(const Look& look, unsigned generation, Loaded loaded, const TreeJob& tree, const std::optional<Found>& mesh = std::nullopt, ModelKeep keep = {}) {
                std::scoped_lock lock(mutex_);
                if (generation != generation_) return;
                const bool ready = loaded.model != nullptr;
                if (ready && mesh) wornBodies_[look] = {*mesh, tree.tree};
                if (ready) AskInstead(loaded.model->clipSettings);
                if (ready && !tree.set) KeepModel(keep, *loaded.model);
                entries_[look] = std::move(loaded);
                // Behind every model already waiting, as abilities can show a moment after the champion does.
                if (ready && tree.set) GameFiles::Run([this, look, tree, generation, keep = std::move(keep)](const Call& call) { AddTree(call, look, tree, generation, keep); }, GameFiles::Priority::Normal, ReadingAbilities);
            }

            // Gives a ready model the abilities, fire modes and hidden parts its tree and clip set say.
            void AddTree(const Call& call, const Look& look, const TreeJob& job, unsigned generation, const ModelKeep& keep) {
                if (!Current(generation)) return;
                TreeFacts facts = TreeOf(call, job.tree, *job.set, false, look);
                std::vector<std::pair<std::string, ClipEffect>> clipEffects;
                std::vector<std::pair<std::string, ClipSettingNames>> clipSettings;
                float chargeSeconds = 0, supportChargeSeconds = 0;
                float fastest = 0; // The speed the tree's roll turns at its full rate at.
                bool supportIsBooster = false;
                std::uint8_t abilityGunEquip = 0;
                bool playsBurstsOnce = false;
                std::uint32_t haltingDashes = 0;
                try {
                    PackageFiles packages;
                    clipEffects = ReadClipEffects(packages, *job.set, look);
                    clipSettings = ReadClipSettings(packages, *job.set);
                } catch (const std::exception&) {
                    // The clips then start no effects and leave the materials as they are.
                }
                try {
                    OpenTables(call);
                    const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                    const Json held = HeldDevice(call, bot, ThirdPersonModel);
                    chargeSeconds = ChargeSecondsOf(held.is_object() ? held : HeldDevice(call, bot, FirstPersonModel));
                    SpinWithDevices(call, bot, held, facts.slots.spinners);
                    AssignPawnEvents(call, bot, facts.slots.deviceSlots);
                    const Json support = SupportDeviceOf(call, bot);
                    supportChargeSeconds = ChargeSecondsOf(support);
                    supportIsBooster = Lower(FormClassOf(call, support)) == "tgdeviceform_booster";
                    abilityGunEquip = AbilityGunEquipOf(call, bot);
                    playsBurstsOnce = PlaysBurstsOnceOf(call, bot);
                    haltingDashes = HaltingDashesOf(call, bot);
                    if (!facts.slots.roll.joint.empty()) {
                        // TgPawn_Yagorath.GetTravelFormSpeedMultPercent: her speed's multiple of the bot's own over the most it gets to.
                        const auto defaults = ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_travelformmaxspeedmult"});
                        const auto most = defaults.find("m_travelformmaxspeedmult");
                        if (most != defaults.end() && most->second.is_number()) fastest = FloatOf(bot, "DEFAULT_SPEED") * most->second.get<float>();
                    }
                } catch (const std::exception&) {
                    // A charged shot then plays the stance's own clip, the booster's clips stay out, nothing rolls or spins
                    // with the weapon's form, and no dash ends in a landing.
                }
                std::scoped_lock lock(mutex_);
                const auto entry = entries_.find(look);
                if (generation != generation_ || entry == entries_.end() || !entry->second.model) return;
                auto model = std::make_shared<Model>(*entry->second.model);
                model->moves = ChampionMoves::Find(*model->clips, facts.slots);
                model->moves.tree.chargeSeconds = chargeSeconds;
                model->moves.tree.supportChargeSeconds = supportChargeSeconds;
                model->moves.tree.abilityGunEquip = abilityGunEquip;
                model->moves.tree.playsBurstsOnce = playsBurstsOnce;
                model->moves.tree.haltingDashes = haltingDashes;
                if (fastest > 0) model->moves.roll.degreesPerUnit = model->moves.roll.degreesPerSecond / fastest;
                if (supportIsBooster) model->moves.tree.flyingEquip = ChampionMoves::SupportEquipSlot;
                model->moves.scales = ChampionMoves::FindScales(*model->clips, facts.scales, model->moves.abilities, model->moves.postures, model->moves.treePostures, model->moves.stance);
                model->moves.movementTurn = ChampionMoves::FindMovementTurn(*model->clips, facts.movementTurn);
                if (look.lobby)
                    for (auto& scale : model->moves.scales)
                        HoldLastKeyUntilPassed(scale.keys);
                model->clipEffects = Placeable(std::move(clipEffects), *model->clips, model->sockets);
                model->clipSettings = FindClipSettings(*model->clips, clipSettings, model->body.get(), model->weapon.get());
                AskInstead(model->clipSettings);
                KeepModel(keep, *model);
                entry->second.model = std::move(model);
            }

            // A dance that can't be read stays null, and the champion stands through it.
            void LoadEmote(const Call& call, const Look& look, int emote, unsigned generation) {
                std::shared_ptr<const Model> model;
                WornBody worn;
                int lod = 0;
                {
                    std::scoped_lock lock(mutex_);
                    const auto entry = entries_.find(look);
                    const auto found = wornBodies_.find(look);
                    if (generation != generation_ || entry == entries_.end() || !entry->second.model || found == wornBodies_.end()) return;
                    model = entry->second.model;
                    worn = found->second;
                    lod = limits_.lod;
                }
                // The clips are baked for the model's bodies, which are the look's at this level of detail.
                const std::string kept = Baked::Key("emote", look, emote, lod);
                if (const auto known = Baked::Find<Baked::Maybe<Emote>>(kept)) {
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) emotes_[{look, emote}] = known->value;
                    return;
                }
                const Baked::Steady steady;
                std::vector<std::uint8_t> file;
                TreeFacts facts;
                std::vector<std::pair<std::string, ClipEffect>> clipEffects;
                try {
                    OpenTables(call);
                    const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", emote);
                    const auto set = device.is_object() ? FindResource(call, IntOf(device, "OWNER_ANIMSET_RES_ID"), "AnimSet") : std::nullopt;
                    if (!set) {
                        if (steady) Baked::KeepMaybe<Emote>(kept, nullptr);
                        return;
                    }
                    file = ReadClips(call, *set, worn.mesh);
                    PackageFiles packages;
                    clipEffects = ReadClipEffects(packages, *set, look);
                    if (worn.tree) {
                        const auto tree = FindResource(call, worn.tree, "AnimTree");
                        const Outfit outfit{look.skin, look.weaponSkin};
                        facts.slots = ReadTreeSlots(packages, tree, false, outfit);
                        facts.scales = ReadClipScales(packages, *set, tree, outfit);
                        facts.movementTurn = ReadMovementTurn(packages, *set, tree);
                    }
                    call("package.close", {{"path", set->package}});
                    call("package.close", {{"path", worn.mesh.package}});
                } catch (const std::exception&) {
                    if (steady) Baked::KeepMaybe<Emote>(kept, nullptr);
                    return;
                }
                GameFiles::RunAside([this, look, emote, generation, model, kept, steady, file = std::make_shared<std::vector<std::uint8_t>>(std::move(file)), facts = std::move(facts), clipEffects = std::move(clipEffects)] {
                    if (!Current(generation)) return;
                    std::shared_ptr<const Emote> baked;
                    try {
                        baked = BakeEmote(std::move(*file), *model, facts, clipEffects);
                        if (steady) Baked::KeepMaybe(kept, baked);
                    } catch (const std::exception&) {
                    }
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) emotes_[{look, emote}] = std::move(baked);
                });
            }

            void LoadMatchIntro(const Call& call, const Look& look, unsigned generation) {
                std::shared_ptr<const Model> model;
                WornBody worn;
                {
                    std::scoped_lock lock(mutex_);
                    const auto entry = entries_.find(look);
                    const auto found = wornBodies_.find(look);
                    if (generation != generation_ || entry == entries_.end() || !entry->second.model || found == wornBodies_.end()) return;
                    model = entry->second.model;
                    worn = found->second;
                }
                std::vector<std::uint8_t> file;
                TreeFacts facts;
                std::string_view introClip;
                try {
                    OpenTables(call);
                    const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                    const Json skeleton = bot.is_object() ? SkeletonOf(call, bot) : Json();
                    const Json sets = skeleton.is_object() ? skeleton.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()) : Json::array();
                    const auto set = sets.empty() ? std::nullopt : FindResource(call, IntOf(sets[0], "ANIM_SET_RES_ID"), "AnimSet");
                    if (set) {
                        PackageFiles packages;
                        auto& setFile = FileOf(packages, set->package);
                        const auto held = std::find_if(MatchIntroClips.begin(), MatchIntroClips.end(), [&](std::string_view clip) { return HoldsClip(setFile, *set, clip); });
                        if (held != MatchIntroClips.end()) introClip = *held;
                    }
                    if (introClip.empty()) return SettleMatchIntro(look, generation, nullptr);
                    // Against the look's own mesh, as every clip: the exporter turns joints its own way per mesh, and against
                    // the match skeleton Bomb King's lobby fuse stands straight up.
                    file = ReadClips(call, *set, worn.mesh);
                    facts = TreeOf(call, IntOf(skeleton, "ANIM_TREE_RES_ID"), *set, false, look);
                    call("package.close", {{"path", set->package}});
                    call("package.close", {{"path", worn.mesh.package}});
                } catch (const std::exception&) {
                    return SettleMatchIntro(look, generation, nullptr);
                }
                GameFiles::RunAside([this, look, generation, model, introClip, file = std::make_shared<std::vector<std::uint8_t>>(std::move(file)), facts = std::move(facts)] {
                    if (!Current(generation)) return;
                    std::shared_ptr<Emote> dance;
                    try {
                        dance = std::make_shared<Emote>();
                        dance->clips = ChampionModel::BakeClips(std::move(*file), *model->body, model->weapon.get(), ChampionModel::Viewpoint::ThirdPerson, JointsOf(model->sockets));
                        dance->start = dance->clips->Find(introClip);
                        // As the match tree went on from the intro's posture to its default one, but faded in while the
                        // intro still moves: held on its last pose, the intro stopped dead, which showed as a cut.
                        dance->loop = ChampionMoves::Find(*dance->clips, facts.slots).stance.idle;
                        dance->loopFadesIn = MatchIntroIntoIdle;
                        // The match tree's, which holds Ruckus's ultimate guns hidden.
                        dance->scales = ChampionMoves::FindScales(*dance->clips, facts.scales);
                    } catch (const std::exception&) {
                        dance.reset();
                    }
                    if (dance && dance->start < 0) dance.reset();
                    SettleMatchIntro(look, generation, std::move(dance));
                });
            }

            void SettleMatchIntro(const Look& look, unsigned generation, std::shared_ptr<const Emote> dance) {
                std::scoped_lock lock(mutex_);
                if (generation == generation_) matchIntros_[look] = {dance ? Status::Ready : Status::Failed, std::move(dance)};
            }

            // A mount's files as the tool gives them. A part already baked comes with no file.
            struct MountFiles {
                std::shared_ptr<Mount> mount;
                Found mesh, set;
                std::string seat;
                std::vector<std::uint8_t> body, clips, rider;
                std::vector<ChampionMoves::ScaleNames> riderScales;
                std::vector<std::pair<std::string, ClipEffect>> clipEffects;
                Limits limits;
                Baked::Steady steady;
            };

            static std::string MountClipsKept(const Found& set, const Found& mesh, const Limits& limits) {
                return Baked::Key("mount clips", set, mesh, limits.lod);
            }

            static std::string RiderClipsKept(const Look& look, MountKind kind, const Limits& limits) {
                return Baked::Key("rider clips", look, kind, limits.lod);
            }

            // A mount Baked keeps, put together with its body and clips, which are kept apart. False when any of it is missing.
            bool LoadKeptMount(const Look& look, int mountSkin, unsigned generation, const std::string& kept, const Limits& limits) {
                const auto known = Baked::Find<KeptMount>(kept);
                if (!known) return false;
                if (known->none) return true;
                Mount& mount = known->mount;
                mount.body = Known(bodies_, known->mesh, generation, BodyKept(known->mesh, limits));
                mount.clips = Known(mountClips_, std::pair(known->set, known->mesh), generation, MountClipsKept(known->set, known->mesh, limits));
                mount.riderClips = Known(riderClips_, std::pair(look, mount.kind), generation, RiderClipsKept(look, mount.kind, limits));
                if (!mount.body || !mount.clips || !mount.riderClips) return false;
                std::scoped_lock lock(mutex_);
                if (generation == generation_) mounts_[{look, mountSkin}] = std::shared_ptr<const Mount>(known, &mount);
                return true;
            }

            // Null for a look that turned out to have no mount to ride.
            static void KeepMount(const std::string& kept, const MountFiles& files, const Mount* mount) {
                if (!files.steady) return;
                auto record = std::make_shared<KeptMount>();
                record->none = !mount;
                if (mount) {
                    record->mount = *mount;
                    record->mount.body = nullptr;
                    record->mount.clips = nullptr;
                    record->mount.riderClips = nullptr;
                    record->mesh = files.mesh;
                    record->set = files.set;
                }
                Baked::Keep<KeptMount>(kept, std::move(record));
            }

            // A mount that can't be read stays null, and its champion rides on foot as before.
            void LoadMount(const Call& call, const Look& look, int mountSkin, unsigned generation) {
                std::shared_ptr<const Model> model;
                WornBody rider;
                Limits limits;
                {
                    std::scoped_lock lock(mutex_);
                    const auto entry = entries_.find(look);
                    const auto found = wornBodies_.find(look);
                    if (generation != generation_ || entry == entries_.end() || !entry->second.model || found == wornBodies_.end()) return;
                    model = entry->second.model;
                    rider = found->second;
                    limits = limits_;
                }
                const std::string kept = Baked::Key("mount", look, mountSkin, limits);
                if (LoadKeptMount(look, mountSkin, generation, kept, limits)) return;
                auto files = std::make_shared<MountFiles>();
                files->limits = limits;
                try {
                    files->mount = ReadMountFiles(call, look, mountSkin, rider, generation, *files);
                } catch (const std::exception&) {
                    files->mount = nullptr;
                }
                if (!files->mount) return KeepMount(kept, *files, nullptr);
                FetchLookImports(call, files->mesh, files->body, limits.materialQuality);
                GameFiles::RunAside([this, look, mountSkin, generation, model, files, kept] {
                    if (!Current(generation)) return;
                    std::shared_ptr<const Mount> baked;
                    try {
                        baked = BakeMount(look, *files, *model, generation);
                        KeepMount(kept, *files, baked.get());
                    } catch (const std::exception&) {
                    }
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) mounts_[{look, mountSkin}] = std::move(baked);
                });
            }

            std::shared_ptr<Mount> ReadMountFiles(const Call& call, const Look& look, int mountSkin, const WornBody& rider, unsigned generation, MountFiles& files) {
                OpenTables(call);
                const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                if (!bot.is_object()) return nullptr;
                const int plain = MountAssemblyOf(call, bot);
                int worn = WornAssembly(call, plain, mountSkin);
                Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", worn);
                auto mesh = assembly.is_object() ? FindDressedMesh(call, assembly) : std::nullopt;
                if (!mesh && worn != plain) {
                    assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", plain);
                    mesh = assembly.is_object() ? FindDressedMesh(call, assembly) : std::nullopt;
                }
                const Json sets = assembly.is_object() ? assembly.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()) : Json::array();
                const auto set = sets.empty() ? std::nullopt : FindResource(call, IntOf(sets[0], "ANIM_SET_RES_ID"), "AnimSet");
                if (!mesh || !set) return nullptr;

                auto mount = std::make_shared<Mount>();
                files.mesh = *mesh;
                files.set = *set;
                if (const int socket = IntOf(assembly, "SOCKET_RES_ID")) {
                    const Json name = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", socket);
                    files.seat = name.is_object() ? SocketJoint(call, *mesh, TextOf(name, "NAME")) : std::string();
                    if (files.seat.empty()) return nullptr;
                    mount->kind = MountKind::Seat;
                }
                const auto known = Known(bodies_, *mesh, generation, BodyKept(*mesh, files.limits));
                if (!known) files.body = ReadMesh(call, *mesh, files.limits.lod, files.limits.textures.largest);
                if (mount->kind != MountKind::Seat) mount->kind = KindOfSkeleton(known ? RootJointName(*known) : RootJointName(files.body));
                const auto riderSet = FindRiderSet(call, bot, mount->kind);
                if (!riderSet) return nullptr;
                if (!Known(mountClips_, std::pair(*set, *mesh), generation, MountClipsKept(*set, *mesh, files.limits))) files.clips = ReadClips(call, *set, *mesh);
                if (!Known(riderClips_, std::pair(look, mount->kind), generation, RiderClipsKept(look, mount->kind, files.limits))) files.rider = ReadClips(call, *riderSet, rider.mesh);
                mount->sockets = AlignedSockets(call, *mesh, *mesh);
                PackageFiles packages;
                if (const auto tree = rider.tree ? FindResource(call, rider.tree, "AnimTree") : std::nullopt) {
                    files.riderScales = ReadRiderScales(packages, *riderSet, *tree, {look.skin, look.weaponSkin, mountSkin, mount->kind});
                    mount->riderBlend = ReadPostureBlend(FileOf(packages, tree->package), *tree, TrackPostureMounted);
                }
                try {
                    files.clipEffects = ReadClipEffects(packages, *set, {0, mountSkin, 0, {}});
                } catch (const std::exception&) {
                    // Its clips then start no effects.
                }
                for (const auto& row : assembly.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
                    const std::string group = EffectGroupName(call, row);
                    auto* into = group == "mount" ? &mount->arriving : group == "alwayson" ? &mount->ridden : nullptr;
                    if (!into || !IntOf(row, "FX_ID")) continue;
                    const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", IntOf(row, "FX_ID"));
                    const Json socket = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(row, "SOCKET_RES_ID"));
                    for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                        const Json resource = RowOf(call, "DATA_SET_RESOURCES", "RES_ID", IntOf(system, "PSC_TEMPLATE_RES_ID"));
                        const std::string name = resource.is_object() ? TextOf(resource, "NAME") : std::string();
                        if (!name.empty()) into->push_back({{Effects::Intern(name), FloatOf(system, "SCALE", 1)}, socket.is_object() ? Lower(TextOf(socket, "NAME")) : std::string()});
                    }
                }
                call("package.close", {{"path", mesh->package}});
                call("package.close", {{"path", set->package}});
                call("package.close", {{"path", riderSet->package}});
                call("package.close", {{"path", rider.mesh.package}});

                const auto defaults = ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_fmountzoomoverride", "m_fmountscaleoverride"});
                const auto number = [&defaults](const char* name) {
                    const auto found = defaults.find(name);
                    return found != defaults.end() && found->second.is_number() ? found->second.get<float>() : 1.0f;
                };
                mount->cameraZoom = number("m_fmountzoomoverride");
                // TgPawn's defaults in script, for a game folder whose ini can't be read.
                constexpr std::array<std::array<float, 3>, 3> ScriptOffsets{{{-300, 0, 50}, {-350, 0, 50}, {-365, 0, 50}}};
                mount->cameraOffset = ReadMountCameraOffset(call, IntOf(bot, "PAWN_CLASS_RES_ID"), mount->kind).value_or(ScriptOffsets[static_cast<std::size_t>(mount->kind)]);
                mount->hitRadius = FloatOf(assembly, "HIT_COLLISION_RADIUS", mount->hitRadius);
                mount->hitHalfHeight = FloatOf(assembly, "HIT_COLLISION_HEIGHT", mount->hitHalfHeight);
                mount->riderScale = number("m_fmountscaleoverride");
                mount->scale = FloatOf(assembly, "SCALE", 1) * mount->riderScale;
                return mount;
            }

            std::shared_ptr<const Mount> BakeMount(const Look& look, MountFiles& files, const Model& model, unsigned generation) {
                Mount& mount = *files.mount;
                mount.body = Shared(bodies_, files.mesh, generation, BodyKept(files.mesh, files.limits), files.steady, [&] { return ChampionModel::BakeMesh(std::move(files.body), ChampionModel::MeshKind::Body, ShadingFrom(files.mesh), LookFrom(files.mesh, files.limits.textures, files.limits.materialQuality, files.limits.skyLight)); });
                mount.clips = Shared(mountClips_, std::pair(files.set, files.mesh), generation, MountClipsKept(files.set, files.mesh, files.limits), files.steady, [&] { return ChampionModel::BakeClips(std::move(files.clips), *mount.body, nullptr, ChampionModel::Viewpoint::ThirdPerson, std::span(&files.seat, 1)); });
                mount.riderClips = Shared(riderClips_, std::pair(look, mount.kind), generation, RiderClipsKept(look, mount.kind, files.limits), files.steady, [&] { return ChampionModel::BakeClips(std::move(files.rider), *model.body, model.weapon.get(), ChampionModel::Viewpoint::ThirdPerson, JointsOf(model.sockets)); });
                mount.moves = ChampionMoves::FindMountRide(*mount.clips, mount.kind == MountKind::Seat);
                mount.riderMoves = ChampionMoves::FindRiderRide(*mount.riderClips, mount.moves);
                mount.onFoot = std::make_shared<const std::vector<int>>(ChampionModel::SameJoints(*mount.riderClips, *model.clips));
                mount.inSaddle = std::make_shared<const std::vector<int>>(ChampionModel::SameJoints(*model.clips, *mount.riderClips));
                mount.riderScales = ChampionMoves::FindScales(*mount.riderClips, files.riderScales);
                if (!files.seat.empty()) mount.seat = mount.clips->FindJoint(files.seat);
                if (mount.moves.stance.idle < 0 || mount.riderMoves.stance.idle < 0 || (mount.kind == MountKind::Seat && mount.seat < 0)) return nullptr;
                mount.clipEffects = Placeable(std::move(files.clipEffects), *mount.clips, mount.sockets);
                return files.mount;
            }

            // The champion's held weapon and the slot value of this device of theirs, with no weapon when either is unknown.
            Owner OwnerOf(const Call& call, int device, const Look& look) {
                OpenTables(call);
                const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                if (!bot.is_object()) return {};
                for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array()))
                    if (IntOf(entry, "DEVICE_ID") == device) return {HeldDevice(call, bot, ThirdPersonModel), IntOf(entry, "SLOT_USED_VALUE_ID")};
                return {};
            }

            static std::filesystem::path GameExecutable() {
                return Runtime::CookedFolder().parent_path().parent_path() / L"Binaries" / L"Win64" / L"Paladins.exe";
            }

            void LoadWeapon(const Call& call, const WeaponKey& weapon, unsigned generation, const std::optional<Look>& owner = std::nullopt) {
                if (!Current(generation)) return;
                auto modes = Baked::Kept<std::vector<ShotStyle>>(Baked::Key("weapon", weapon.device, weapon.skin, weapon.weaponSkin, weapon.projectile, weapon.radius, owner), [&](std::vector<ShotStyle>& read) { read = ReadWeapon(call, weapon, owner); });
                if (std::any_of(modes->begin(), modes->end(), [](const ShotStyle& mode) { return mode.pellets > 1; })) Pellets::ReadRandoms(GameExecutable());
                std::scoped_lock lock(mutex_);
                if (generation != generation_) return;
                const auto effectsPriority = weaponsAhead_.contains(weapon) ? GameFiles::Priority::Idle : GameFiles::Priority::Normal;
                for (const auto& mode : *modes) {
                    if (const std::pair projectile{mode.projectile, mode.projectileAssembly}; mode.projectile && projectiles_.try_emplace(projectile).second) GameFiles::Run([this, projectile, generation](const Call& call) { LoadProjectile(call, projectile, generation); }, GameFiles::Priority::Normal, ReadingWeapons);
                    if (mode.chain && chains_.try_emplace(mode.chain).second) GameFiles::Run([this, chain = mode.chain, generation](const Call& call) { LoadChain(call, chain, generation); }, GameFiles::Priority::Normal, ReadingWeapons);
                    RequestEffectsOf(mode, effectsPriority);
                }
                weapons_[weapon] = std::move(modes);
            }

            std::vector<ShotStyle> ReadWeapon(const Call& call, const WeaponKey& weapon, const std::optional<Look>& owner) {
                const int device = weapon.device;
                std::vector<ShotStyle> modes;
                // Read against a copy, so readsMutex_ isn't held while the tool answers; what is learned is kept.
                ClassCache classes;
                {
                    std::scoped_lock lock(readsMutex_);
                    classes = classes_;
                }
                try {
                    modes = ReadFireModes(call, device, classes, {0, weapon.skin, weapon.weaponSkin, {}}, [&]() { return owner ? OwnerOf(call, device, *owner) : Owner{}; }, weapon.projectile, weapon.radius);
                } catch (const std::exception&) {
                    // Its shots draw nothing, and the view carries on without them.
                }
                std::scoped_lock lock(readsMutex_);
                classes_.merge(classes);
                return modes;
            }

            static void RequestEffectsOf(const ShotStyle& mode, GameFiles::Priority priority) {
                const auto request = [priority](std::initializer_list<const Effects::ShotEffects*> looks) {
                    for (const auto* effects : looks)
                        if (effects) Effects::Request(*effects, priority);
                };
                const auto requestRows = [priority](std::initializer_list<const std::vector<SocketRow>*> lists) {
                    for (const auto* rows : lists)
                        for (const auto& row : *rows)
                            Effects::Request(row.systems, priority);
                };
                request({mode.effects.get(), mode.ownEffects.get(), mode.blastlessEffects.get()});
                requestRows({&mode.moreRows, &mode.ownMoreRows});
                for (const auto& swapped : mode.swapped) {
                    request({swapped.effects.get(), swapped.ownEffects.get()});
                    requestRows({&swapped.moreRows, &swapped.ownMoreRows});
                }
            }

            // A projectile with nothing to draw stays null, as one still being read is.
            void LoadProjectile(const Call& call, std::pair<int, int> projectile, unsigned generation) {
                if (!Current(generation)) return;
                const std::string kept = Baked::Key("projectile", projectile.first, projectile.second);
                if (const auto known = Baked::Find<Baked::Maybe<ProjectileMesh>>(kept)) {
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) projectiles_[projectile] = known->value;
                    return;
                }
                const Baked::Steady steady;
                std::optional<ProjectileFiles> files;
                try {
                    files = ReadProjectileFiles(call, projectile.first, projectile.second);
                } catch (const std::exception&) {
                }
                if (!files) {
                    if (steady) Baked::KeepMaybe<ProjectileMesh>(kept, nullptr);
                    return;
                }
                GameFiles::RunAside([this, projectile, generation, kept, steady, files = std::make_shared<ProjectileFiles>(std::move(*files))] {
                    if (!Current(generation)) return;
                    std::shared_ptr<const ProjectileMesh> mesh;
                    try {
                        mesh = BakeProjectile(std::move(*files));
                        if (steady) Baked::KeepMaybe(kept, mesh);
                    } catch (const std::exception&) {
                    }
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) projectiles_[projectile] = std::move(mesh);
                });
            }

            void LoadChain(const Call& call, int assembly, unsigned generation) {
                if (!Current(generation)) return;
                const std::string kept = Baked::Key("chain", assembly);
                if (const auto known = Baked::Find<Baked::Maybe<ProjectileMesh>>(kept)) {
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) chains_[assembly] = known->value;
                    return;
                }
                const Baked::Steady steady;
                std::optional<ProjectileFiles> files;
                try {
                    files = ReadChainFiles(call, assembly);
                } catch (const std::exception&) {
                }
                if (!files) {
                    if (steady) Baked::KeepMaybe<ProjectileMesh>(kept, nullptr);
                    return;
                }
                GameFiles::RunAside([this, assembly, generation, kept, steady, files = std::make_shared<ProjectileFiles>(std::move(*files))] {
                    if (!Current(generation)) return;
                    std::shared_ptr<const ProjectileMesh> mesh;
                    try {
                        mesh = BakeChain(std::move(*files));
                        if (steady) Baked::KeepMaybe(kept, mesh);
                    } catch (const std::exception&) {
                    }
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) chains_[assembly] = std::move(mesh);
                });
            }

            // One that can't be read draws as a plain marker.
            void LoadPiece(const Call& call, const WornPiece& piece, bool pets, unsigned generation) {
                if (!Current(generation)) return;
                const std::string kept = Baked::Key(pets ? "pet" : "deployable", piece);
                if (auto known = Baked::Find<PieceLook>(kept)) {
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) (pets ? pets_ : deployables_)[piece] = std::move(known);
                    return;
                }
                const Baked::Steady steady;
                auto files = std::make_shared<PieceFiles>();
                try {
                    *files = pets ? ReadPetFiles(call, piece) : ReadDeployableFiles(call, piece);
                } catch (const std::exception&) {
                    files->look = std::make_shared<PieceLook>();
                }
                GameFiles::RunAside([this, piece, pets, generation, files, kept, steady] {
                    if (!Current(generation)) return;
                    auto look = BakePiece(*files);
                    if (steady) Baked::Keep(kept, look);
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) (pets ? pets_ : deployables_)[piece] = std::move(look);
                });
            }

            void LoadWallPillar(const Call& call, int assembly, int skin, unsigned generation) {
                if (!Current(generation)) return;
                const std::string kept = Baked::Key("wall pillar", assembly, skin);
                if (auto known = Baked::Find<WallPillar>(kept)) {
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) wallPillars_[{assembly, skin}] = std::move(known);
                    return;
                }
                const Baked::Steady steady;
                auto files = std::make_shared<WallPillarFiles>();
                try {
                    *files = ReadWallPillarFiles(call, assembly, skin);
                } catch (const std::exception&) {
                    files->pillar = std::make_shared<WallPillar>();
                }
                GameFiles::RunAside([this, assembly, skin, generation, files, kept, steady] {
                    if (!Current(generation)) return;
                    auto pillar = BakeWallPillar(*files);
                    if (steady) Baked::Keep(kept, pillar);
                    std::scoped_lock lock(mutex_);
                    if (generation == generation_) wallPillars_[{assembly, skin}] = std::move(pillar);
                });
            }

            // With the model, since asking only at the first shot seen would start the tool again.
            void LoadHeldWeapon(const Call& call, int device, const Look& look, unsigned generation) {
                const WeaponKey weapon{device, look.skin, look.weaponSkin};
                {
                    std::scoped_lock lock(mutex_);
                    if (!weapon.device || generation != generation_ || !weapons_.try_emplace(weapon).second) return;
                }
                LoadWeapon(call, weapon, generation);
            }

            // As a model's, with what the tree says read on the tool's thread too.
            struct HandFiles {
                std::shared_ptr<Hands> hands;
                Found held;
                std::optional<Found> arms;
                std::vector<std::uint8_t> armsFile, heldFile, clipsFile;
                TreeFacts tree;
                float chargeSeconds = 0, supportChargeSeconds = 0;
                std::uint8_t abilityGunEquip = 0;
                bool playsBurstsOnce = false;
                std::uint32_t haltingDashes = 0;
                std::optional<ChampionModel::ShownOnDemand> onDemand; // Of the held model.
                std::vector<std::pair<std::string, CameraKick>> kicks;
                std::vector<std::pair<std::string, ClipEffect>> clipEffects;
                std::vector<std::pair<std::string, ClipSettingNames>> clipSettings;
                Quality::TextureSizing textures{HandsTextureSize};
                int materialQuality = 0;
                bool skyLight = false;
                Baked::Steady steady;
            };

            static std::string HandBodyKept(const Found& mesh, const Limits& limits) {
                return Baked::Key("hand body", mesh, limits.hands, limits.materialQuality, limits.skyLight);
            }

            static std::string HandClipsKept(const Found& held, const std::optional<Found>& arms) {
                return Baked::Key("hand clips", held, arms);
            }

            // As LoadKeptModel.
            bool LoadKeptHands(const Look& look, unsigned generation, const std::string& kept, const Limits& limits) {
                const auto known = Baked::Find<KeptHands>(kept);
                if (!known) return false;
                Hands& hands = known->hands;
                if (!known->ownArms) hands.arms = Known(handBodies_, known->arms ? *known->arms : known->held, generation, HandBodyKept(known->arms ? *known->arms : known->held, limits));
                if (known->arms && !known->ownWeapon) hands.weapon = Known(handBodies_, known->held, generation, HandBodyKept(known->held, limits));
                hands.clips = Known(handClips_, std::pair(known->held, known->arms), generation, HandClipsKept(known->held, known->arms));
                if (!hands.arms || !hands.clips || (known->arms && !hands.weapon)) return false;
                PublishHands(look, generation, {Status::Ready, std::shared_ptr<const Hands>(known, &hands), {}});
                return true;
            }

            static void KeepHands(const std::string& kept, const HandFiles& files, const Hands& hands) {
                auto record = std::make_shared<KeptHands>(KeptHands{hands, files.held, files.arms, !files.arms && files.onDemand, files.onDemand.has_value()});
                if (!record->ownArms) record->hands.arms = nullptr;
                if (!record->ownWeapon) record->hands.weapon = nullptr;
                record->hands.clips = nullptr;
                Baked::Keep<KeptHands>(kept, std::move(record));
            }

            void LoadHands(const Call& call, const Look& look, unsigned generation) {
                if (!Current(generation)) return;
                const Limits limits = CurrentLimits();
                const std::string kept = Baked::Key("hands", look, limits.hands, limits.materialQuality, limits.skyLight);
                if (LoadKeptHands(look, generation, kept, limits)) return;
                const Baked::Steady steady;
                try {
                    auto files = std::make_shared<HandFiles>(ReadHandFiles(call, look, generation, limits));
                    files->steady = steady;
                    files->textures = limits.hands;
                    files->materialQuality = limits.materialQuality;
                    files->skyLight = limits.skyLight;
                    FetchLookImports(call, files->arms ? *files->arms : files->held, files->armsFile, limits.materialQuality, files->arms ? std::nullopt : files->onDemand);
                    if (files->arms) FetchLookImports(call, files->held, files->heldFile, limits.materialQuality, files->onDemand);
                    GameFiles::RunAside([this, look, generation, files, kept, limits] {
                        if (!Current(generation)) return;
                        LoadedHands loaded;
                        try {
                            loaded = {Status::Ready, BakeHands(*files, generation, limits), {}};
                            if (files->steady) KeepHands(kept, *files, *loaded.hands);
                        } catch (const std::exception& failure) {
                            loaded = {Status::Failed, nullptr, failure.what()};
                        }
                        PublishHands(look, generation, std::move(loaded));
                    });
                } catch (const std::exception& failure) {
                    PublishHands(look, generation, {Status::Failed, nullptr, failure.what()});
                }
            }

            void PublishHands(const Look& look, unsigned generation, LoadedHands loaded) {
                std::scoped_lock lock(mutex_);
                if (generation != generation_) return;
                if (loaded.hands) AskInstead(loaded.hands->clipSettings);
                hands_[look] = std::move(loaded);
            }

            static Socket SocketNamed(const std::string& name) {
                auto lower = Lower(name);
                // An effect group's place is a display group, FXORIGIN_COG or FXORIGIN_Head, named after this.
                if (constexpr std::string_view Place = "fxorigin_"; lower.starts_with(Place)) lower.erase(0, Place.size());
                const auto has = [&lower](std::string_view word) { return lower.find(word) != std::string::npos; };
                if (has("origin") || has("feet")) return Socket::Feet;
                if (has("head")) return Socket::Head;
                if (has("shell") || has("back")) return Socket::Back;
                if (has("l_hand") || has("l_forearm")) return Socket::LeftHand;
                if (has("r_hand") || has("r_forearm") || has("wso_")) return Socket::RightHand;
                return Socket::Centre;
            }
            AbilityEffects ReadAbilityEffectRows(const Call& call, const Look& look) {
                // DATA_SET_BOT_DEVICES' slot values in the chains' order, and the weapon's.
                constexpr std::array<int, ChampionMoves::AbilitySlots> SlotValues = {996, 200, 199, 198};
                constexpr int WeaponSlot = 221;
                OpenTables(call);
                AbilityEffects found;
                const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                if (!bot.is_object()) return found;
                const auto defaults = ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"c_ffxscalesize", "c_fnexttakehitdisplaydelay", "m_bshouldapplyccimmuneoverlay", "c_ftempestrampuprate", "c_ftempsetrampdownrate"});
                if (const auto size = defaults.find("c_ffxscalesize"); size != defaults.end() && size->second.is_number() && size->second.get<float>() > 0) found.effectSize = size->second.get<float>();
                found.takeHitDelay = NumberIn(defaults, "c_fnexttakehitdisplaydelay", found.takeHitDelay);
                found.showsControlImmunity = FlagIn(defaults, "m_bshouldapplyccimmuneoverlay", true);
                const Effects::Parameter size{"charactersize", found.effectSize};
                found.healed.system = Effects::Intern("FX_Generic_Status.Particles.FX_Gen_Stat_Healing_Loop_3P", {&size, 1});
                found.shielded.system = Effects::Intern("FX_Generic_Status.Particles.FX_Gen_Shield_A", {&size, 1});
                found.mounted.system = Effects::Intern("FX_Generic_Combat.Particles.FX_Mounting_A");
                std::map<int, std::string> names;
                const auto nameOf = [&](int resource) -> const std::string& {
                    auto known = names.find(resource);
                    if (known == names.end()) {
                        const Json row = resource ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource) : Json();
                        known = names.emplace(resource, row.is_object() ? TextOf(row, "NAME") : std::string()).first;
                    }
                    return known->second;
                };
                const std::string& pawnName = nameOf(IntOf(bot, "PAWN_CLASS_RES_ID"));
                const std::string pawnClass = Lower(pawnName.substr(pawnName.rfind('.') + 1));
                // The held weapon's Fire group plays as a device starts, for Tyra's grenade and Torvald's ultimate alone as it
                // shoots (TgWeaponMeshActor.m_PlayFireEffectsOn).
                const auto weaponFires = [&](int slot) {
                    const bool waits = (pawnClass == "tgpawn_tyra" && slot == SlotValues[0]) || (pawnClass == "tgpawn_gauntlet" && slot == SlotValues[3]);
                    return waits ? AbilityEffect::When::Fire : AbilityEffect::When::Start;
                };
                std::vector<int> assemblies = {IntOf(bot, "CORE_ASM_ID"), IntOf(bot, "BODY_ASM_ID")};
                const auto swaps = SkinEffectSwaps(call, look);
                if (const float up = NumberIn(defaults, "c_ftempestrampuprate", 0), down = NumberIn(defaults, "c_ftempsetrampdownrate", 0); up > 0 && down > 0) {
                    constexpr int TempestFx = 6870; // TGPAWN_GROHK_TEMPEST_OVERLY_FX_ID
                    found.ultimateSheen = {OverlayOfEffect(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, TempestFx))).everyone, 1 / up, 1 / down};
                }
                std::size_t weaponAt = SIZE_MAX; // In assemblies.
                SetupGroups weaponSetUp;
                // The third-person clips are exported against the worn body, whose joints the sockets are put in terms of.
                const auto bodyMesh = FindWornMesh(call, IntOf(bot, "BODY_ASM_ID"), look.skin);
                std::array<ScriptedGroupSets, ChampionMoves::AbilitySlots> scripted;
                std::array<std::string, ChampionMoves::AbilitySlots> forms;   // Lowercase.
                std::array<float, ChampionMoves::AbilitySlots> firstRanges{}; // Engine units, of each ability's first fire mode.
                constexpr int RangeProperty = 5;
                constexpr float UnitsPerTableUnit = 16;
                const auto rangeOf = [](const Json& mode) {
                    for (const auto& property : mode.value("DATA_SET_DEVICE_MODE_PROPERTIES", Json::array()))
                        if (IntOf(property, "PROP_ID") == RangeProperty) return FloatOf(property, "BASE_VALUE", 0) * UnitsPerTableUnit;
                    return 0.0f;
                };
                struct SupportForm {
                    int slot;
                    std::uint8_t equip;
                    std::string form; // Lowercase.
                    ScriptedGroupSets scripted;
                };
                std::vector<SupportForm> supportForms;
                // Groups a form's Generic1 turns on itself, some by what it is told: the souls that come back to Seris, as many
                // as that says, where Azaan's ultimate comes down, Caspian's rush and whirl, the dash out of Vatu's ultimate,
                // Ruckus's landing.
                struct GenericGroup {
                    std::string_view form, group;
                    RingCue cue;
                    bool leftBehind = false;
                };
                static const GenericGroup GenericGroups[] = {
                    {"tgdeviceform_rendsoul", "generic1", {.parameter = "healstacks"}},
                    {"tgdeviceform_azaanultslam", "azaan_ult_explosion", {}, true},
                    {"tgdeviceform_caspianmovement", "caspianfconespin", {.told = 1, .endsAt = 2}},
                    {"tgdeviceform_caspianmovement", "caspianfballspin", {.told = 2, .endsAt = 3}},
                    {"tgdeviceform_shadowult", "vatuultcharge", {.told = 2, .endsAt = 0}},
                    {"tgdeviceform_advance", "land_special"},
                };
                const auto genericGroup = [](const std::string& form, std::uint8_t equip, const std::string& group) -> std::optional<GenericGroup> {
                    const auto own = std::ranges::find_if(GenericGroups, [&](const GenericGroup& each) { return form == each.form && group == each.group; });
                    if (own == std::end(GenericGroups)) return std::nullopt;
                    GenericGroup found = *own;
                    found.cue.slot = equip;
                    return found;
                };
                for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
                    const int slot = IntOf(entry, "SLOT_USED_VALUE_ID");
                    const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
                    if (!device.is_object()) continue;
                    Json modes = device.value("DATA_SET_DEVICE_MODES", Json::array());
                    std::stable_sort(modes.begin(), modes.end(), [](const Json& a, const Json& b) { return IntOf(a, "FIRE_MODE_SEQUENCE") < IntOf(b, "FIRE_MODE_SEQUENCE"); });
                    for (const auto& mode : modes)
                        if (const int deployable = IntOf(mode, "DEPLOYABLE_ID"); deployable > 0 && std::find(found.deployables.begin(), found.deployables.end(), deployable) == found.deployables.end()) found.deployables.push_back(deployable);
                    if (const auto support = std::find_if(SupportSlots.begin(), SupportSlots.end(), [slot](const auto& each) { return each.first == slot; }); support != SupportSlots.end()) {
                        const std::string& form = nameOf(IntOf(device, "DEVICE_FORM_CLASS_RES_ID"));
                        auto& kept = found.support[support->second];
                        kept.device = IntOf(device, "DEVICE_ID");
                        kept.chargeSeconds = ChargeSecondsOf(device);
                        for (const auto& mode : modes)
                            kept.ranges.push_back(rangeOf(mode));
                        supportForms.push_back({slot, support->second, Lower(form.substr(form.rfind('.') + 1)), form.empty() ? ScriptedGroupSets() : ScriptedGroups(call, form.substr(form.rfind('.') + 1))});
                        continue;
                    }
                    const auto ability = std::find(SlotValues.begin(), SlotValues.end(), slot);
                    if (slot != WeaponSlot && ability == SlotValues.end()) continue;
                    if (const int model = IntOf(device, ThirdPersonModel)) {
                        if (slot == WeaponSlot && weaponAt == SIZE_MAX) {
                            weaponAt = assemblies.size();
                            weaponSetUp = WeaponSetupGroups(call, device);
                        }
                        assemblies.push_back(model);
                    }
                    if (ability == SlotValues.end()) continue;
                    const std::string& form = nameOf(IntOf(device, "DEVICE_FORM_CLASS_RES_ID"));
                    if (form.empty()) continue;
                    const auto index = static_cast<std::size_t>(ability - SlotValues.begin());
                    forms[index] = Lower(form.substr(form.rfind('.') + 1));
                    scripted[index] = ScriptedGroups(call, form.substr(form.rfind('.') + 1));
                    if (!modes.empty()) firstRanges[index] = rangeOf(modes.front());
                }
                for (std::size_t which = 0; which < assemblies.size(); ++which) {
                    const int assembly = assemblies[which];
                    constexpr std::size_t OwnAssemblies = 2; // The core and the body lead the list.
                    const Json row = AssemblyWithEffects(call, WornAssembly(call, assembly, look));
                    if (!row.is_object()) continue;
                    // The rows' sockets are the worn assembly's own mesh's, read once something asks for them.
                    std::optional<std::map<std::string, MeshSocket>> sockets;
                    const auto socketOf = [&](const std::string& name) -> const MeshSocket* {
                        if (!sockets) {
                            auto mesh = FindResource(call, IntOf(row, "MESH_RES_ID"), "SkeletalMesh");
                            if (!mesh) mesh = FindMesh(call, assembly);
                            sockets = mesh ? AlignedSockets(call, *mesh, bodyMesh ? *bodyMesh : *mesh) : std::map<std::string, MeshSocket>();
                            if (mesh) call("package.close", {{"path", mesh->package}});
                        }
                        const auto known = sockets->find(Lower(name));
                        return known == sockets->end() ? nullptr : &known->second;
                    };
                    // Every system and decal of an effect, where a socket of this assembly's mesh puts them.
                    const auto addEffect = [&](std::vector<AbilityEffect>& list, AbilityEffect::When when, int fx, const std::string& socketName, std::optional<Socket> unnamed = std::nullopt, std::optional<std::uint8_t> beamTarget = std::nullopt) {
                        const Socket socket = socketName.empty() && unnamed ? *unnamed : SocketNamed(socketName);
                        const MeshSocket* onMesh = socketName.empty() ? nullptr : socketOf(socketName);
                        const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, fx));
                        std::vector<Effects::Placed> placed;
                        for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                            // What the game puts over the owner's own screen.
                            if (Lower(nameOf(IntOf(system, "FX_DISPLAY_GROUP_RES_ID"))).find("camera") != std::string::npos) continue;
                            const std::string name = nameOf(IntOf(system, "PSC_TEMPLATE_RES_ID"));
                            if (name.empty() || Lower(name) == "none" || Lower(name).find("_cam") != std::string::npos) continue;
                            placed.push_back({Effects::Intern(name), FloatOf(system, "SCALE", 1)});
                        }
                        if (when == AbilityEffect::When::While || when == AbilityEffect::When::Firing)
                            for (const Effects::Placed& decal : DecalsOf(call, special))
                                placed.push_back(decal);
                        for (const Effects::Placed& each : placed) {
                            AbilityEffect added{each, socket};
                            added.when = when;
                            added.beamTarget = beamTarget.value_or(0);
                            added.beamNeedsTarget = beamTarget.has_value();
                            if (onMesh) added.onMesh = *onMesh;
                            if (std::none_of(list.begin(), list.end(), [&added](const AbilityEffect& other) { return other.placed == added.placed && other.socket == added.socket && other.onMesh.joint == added.onMesh.joint && other.onMesh.offset == added.onMesh.offset && other.when == added.when && other.beamTarget == added.beamTarget; })) list.push_back(added);
                        }
                    };
                    // Beams a form's script makes from an effect of its own (a TgBeamHelper) rather than a display group,
                    // on a socket of the core: Khan's pull, from his hand to whoever his ultimate grabbed
                    // (TgDeviceForm_VanguardUlt.ConnectBeamToTarget).
                    struct ScriptBeam {
                        std::string_view form;
                        int fx;
                        const char* socket;
                    };
                    static constexpr ScriptBeam ScriptBeams[] = {{"tgdeviceform_vanguardult", 10958, "CSO_FX_L_Hand_01"}};
                    for (std::size_t ability = 0; which == 0 && ability < forms.size(); ++ability)
                        for (const auto& beam : ScriptBeams)
                            if (forms[ability] == beam.form) addEffect(found.bySlot[ability], AbilityEffect::When::While, beam.fx, beam.socket, std::nullopt, 0);
                    for (const auto& effect : row.value("DATA_SET_ASM_MESH_FXS", Json::array())) {
                        const auto group = Lower(nameOf(IntOf(effect, "DISPLAY_GROUP_RES_ID")));
                        if (const std::string& socket = nameOf(IntOf(effect, "SOCKET_RES_ID")); which < OwnAssemblies && group.starts_with("fxorigin_") && !socket.empty() && !found.origins.contains(group))
                            if (const MeshSocket* onMesh = socketOf(socket)) found.origins.emplace(group, *onMesh);
                        if (!IntOf(effect, "FX_ID")) continue;
                        const int rowSlot = IntOf(effect, "SLOT_VALUE_ID");
                        const auto add = [&](std::vector<AbilityEffect>& list, AbilityEffect::When when, std::optional<Socket> unnamed = std::nullopt, std::optional<std::uint8_t> beamTarget = std::nullopt) { addEffect(list, when, IntOf(effect, "FX_ID"), nameOf(IntOf(effect, "SOCKET_RES_ID")), unnamed, beamTarget); };
                        // With no socket a row hangs on the mesh's own origin, which is at the feet.
                        if (which < OwnAssemblies && rowSlot == 0 && group == "whilealive") add(found.alive, AbilityEffect::When::While, Socket::Feet);
                        if (which < OwnAssemblies && rowSlot == 0 && group == "alwayson") add(found.always, AbilityEffect::When::While, Socket::Feet);
                        if (which < OwnAssemblies && rowSlot == 0 && group == "takehit") add(found.takeHit, AbilityEffect::When::Start, Socket::Feet);
                        if (which < OwnAssemblies && rowSlot == 0 && group == "pawndied") add(found.died, AbilityEffect::When::Start, Socket::Feet);
                        if (which < OwnAssemblies && rowSlot == WeaponSlot && group == "fireaimed") add(found.fireAimed, AbilityEffect::When::While, Socket::Head);
                        if (const auto held = which == weaponAt && rowSlot == 0 ? HeldWhenOf(group, pawnClass, weaponSetUp.weapon) : std::nullopt) {
                            const std::size_t before = found.held.size();
                            add(found.held, AbilityEffect::When::While, Socket::RightHand);
                            for (std::size_t each = before; each < found.held.size(); ++each)
                                found.held[each].heldWhen = *held;
                        }

                        // The groups TgDeviceForm plays for the device's slot itself, then those its own script names. StartFire
                        // and StopFire play on the body and the device's own mesh, never on the held weapon's
                        // (TgDeviceForm.ActivateFxGroup).
                        const auto whenOf = [&](int slot, const ScriptedGroupSets& script, AbilityEffect::When fires) -> std::optional<AbilityEffect::When> {
                            if (rowSlot == slot) {
                                if (group == "whilefiring" || group == "fireloop") return AbilityEffect::When::While;
                                if (group == "buildup" || (group == "startfire" && which != weaponAt)) return AbilityEffect::When::Start;
                                if (group == "fire") return fires;
                                if (group == "stopfire" && which != weaponAt) return AbilityEffect::When::Stop;
                            }
                            if (rowSlot != 0 && rowSlot != slot) return std::nullopt;
                            if (const auto named = script.worn.find(group); named != script.worn.end()) return named->second;
                            if (const auto named = script.weapon.find(group); which == weaponAt && named != script.weapon.end()) return named->second;
                            return std::nullopt;
                        };
                        std::optional<Effects::Role> ofShots;
                        if (which >= OwnAssemblies && rowSlot != 0) {
                            if (group == "whilefiring" || group == "fireloop") ofShots = Effects::Role::Loop;
                            if (group == "fire") ofShots = Effects::Role::Muzzle;
                        }

                        const auto addFired = [&](std::vector<AbilityEffect>& list, AbilityEffect::When when, std::optional<std::uint8_t> beamTarget = std::nullopt) {
                            const std::size_t before = list.size();
                            add(list, when, std::nullopt, beamTarget);
                            for (std::size_t each = before; each < list.size(); ++each)
                                list[each].ofShots = ofShots;
                        };

                        const auto addMarks = [&](std::vector<AbilityMark>& list, AbilityMark laid) {
                            for (const Effects::Decal& decal : DecalRowsOf(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID"))))) {
                                laid.decal = {Effects::InternDecal(decal), 1};
                                laid.lifetime = decal.lifetime;
                                if (laid.lifetime > 0) list.push_back(laid);
                            }
                        };

                        const auto addCued = [&](const RingCue& cue, bool leftBehind) {
                            std::vector<AbilityEffect> added;
                            add(added, AbilityEffect::When::Start);
                            for (auto& each : added)
                                found.cued.push_back({cue, std::move(each), leftBehind});
                        };
                        const auto addGeneric = [&](const std::string& form, int slot, std::uint8_t equip) {
                            if (rowSlot != 0 && rowSlot != slot) return;
                            if (const auto own = genericGroup(form, equip, group)) addCued(own->cue, own->leftBehind);
                        };
                        // TgPawn.PlayTeleportFx, whose last two types TgPawn_Kinessa keeps for her Transporter.
                        if (rowSlot == 0 && (group == "teleportorigin" || group == "teleporttarget"))
                            for (std::uint8_t type = group == "teleportorigin" ? 1 : 2; type <= 6; type += 2)
                                addCued({.code = EventCode::Teleport, .slot = type}, true);
                        if (rowSlot == 0 && group == "kinessaphaseout") addCued({.code = EventCode::Teleport, .slot = 5, .endsAt = 6}, false);
                        if (rowSlot == 0 && group == "kinessaphasein") addCued({.code = EventCode::Teleport, .slot = 6}, false);

                        for (const auto& support : supportForms) {
                            addGeneric(support.form, support.slot, support.equip);
                            auto& list = found.support[support.equip].effects;
                            if (const auto when = whenOf(support.slot, support.scripted, AbilityEffect::When::Fire)) addFired(list, *when);
                            if (const auto fired = support.scripted.formFires.find(group); fired != support.scripted.formFires.end() && which != weaponAt && (rowSlot == 0 || rowSlot == support.slot)) {
                                const std::size_t before = list.size();
                                add(list, AbilityEffect::When::Fire);
                                for (std::size_t each = before; each < list.size(); ++each)
                                    list[each].gun = fired->second;
                            }
                        }
                        for (std::size_t ability = 0; ability < SlotValues.size(); ++ability) {
                            addGeneric(forms[ability], SlotValues[ability], ChampionMoves::AbilityEquipSlotOf[ability]);
                            auto when = whenOf(SlotValues[ability], scripted[ability], which == weaponAt ? weaponFires(SlotValues[ability]) : AbilityEffect::When::Fire);
                            if (!when && rowSlot == 0 && forms[ability] == "tgdeviceform_corvusdagger" && group == "corvusteleport_beam") when = AbilityEffect::When::Teleport;
                            // Imani's board and the frost from her hands: the core's Generic3, which Frostfire Glide turns on in
                            // native code (no script does; TgPawn_Imani.OnRespawn turns it off).
                            if (!when && rowSlot == 0 && which < OwnAssemblies && forms[ability] == "tgdeviceform_imanif" && group == "generic3") when = AbilityEffect::When::While;
                            if (which == weaponAt && rowSlot == 0 && forms[ability] == "tgdeviceform_shatterfall" && group == "generic1") addMarks(found.marks[ability], {.when = AbilityEffect::When::Fire, .ahead = 500});
                            if (which < OwnAssemblies && forms[ability] == "tgdeviceform_vanguardult" && group == "khanultimpact") addMarks(found.marks[ability], {.crash = true});
                            if (!when || (*when == AbilityEffect::When::Fire && group != "fire")) continue;
                            // Grohk's Tempest arcs to the first and second player each of its shots hits, and to none without
                            // (TgDeviceForm_Tempest.SetTargetArcingBeamEffect).
                            const auto arc = group == "grohk_tempest1" ? std::optional<std::uint8_t>(0) : group == "grohk_tempest2" ? std::optional<std::uint8_t>(1) : std::nullopt;
                            addFired(found.bySlot[ability], *when, arc);
                            if (*when != AbilityEffect::When::While && *when != AbilityEffect::When::Firing) addMarks(found.marks[ability], {.when = *when});
                            if (*when == AbilityEffect::When::While && !found.overlays[ability].Any()) found.overlays[ability] = OverlayOfEffect(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID"))));
                        }
                    }
                }
                // The first-person held model's rows for each ability's and support device's slot, and those its form's script
                // turns on there, as Imani's flame cannon.
                const Json heldOwn = HeldDevice(call, bot, FirstPersonModel);
                const Json heldOwnRow = heldOwn.is_object() ? AssemblyWithEffects(call, WornAssembly(call, IntOf(heldOwn, FirstPersonModel), look)) : Json();
                for (const auto& effect : heldOwnRow.is_object() ? heldOwnRow.value("DATA_SET_ASM_MESH_FXS", Json::array()) : Json::array()) {
                    using When = AbilityEffect::When;
                    const int rowSlot = IntOf(effect, "SLOT_VALUE_ID");
                    const auto group = Lower(nameOf(IntOf(effect, "DISPLAY_GROUP_RES_ID")));
                    if (!IntOf(effect, "FX_ID")) continue;
                    const auto addAll = [&](std::vector<HandAbilityEffect>& list, When when, std::optional<Effects::Role> ofShots) {
                        std::string socket = Lower(nameOf(IntOf(effect, "SOCKET_RES_ID")));
                        if (socket == "none") socket.clear();
                        const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
                        for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                            const std::string name = nameOf(IntOf(system, "PSC_TEMPLATE_RES_ID"));
                            if (name.empty() || Lower(name) == "none") continue;
                            const bool onScreen = Lower(nameOf(IntOf(system, "FX_DISPLAY_GROUP_RES_ID"))).find("camera") != std::string::npos || Lower(name).find("_cam") != std::string::npos;
                            list.push_back({{{Effects::Intern(name), FloatOf(system, "SCALE", 1)}, socket}, when, onScreen, onScreen ? std::nullopt : ofShots});
                        }
                    };
                    const auto addFor = [&](int slot, const ScriptedGroupSets& script, std::vector<HandAbilityEffect>& list) {
                        std::optional<When> when;
                        std::optional<Effects::Role> ofShots;
                        if (rowSlot == slot && (group == "whilefiring" || group == "fireloop")) {
                            when = When::While;
                            ofShots = Effects::Role::Loop;
                        } else if (rowSlot == slot && group == "fire") {
                            when = weaponFires(slot);
                            ofShots = Effects::Role::Muzzle;
                        } else if (rowSlot == slot && group == "buildup") {
                            when = When::Start;
                        } else if (const auto named = script.held.find(group); named != script.held.end() && (rowSlot == 0 || rowSlot == slot)) {
                            when = named->second;
                        }
                        if (when && (*when != When::Fire || group == "fire") && *when != When::Teleport) addAll(list, *when, ofShots);
                    };
                    for (std::size_t ability = 0; ability < SlotValues.size(); ++ability) {
                        addFor(SlotValues[ability], scripted[ability], found.firstPerson[ability]);
                        const auto cued = rowSlot == 0 ? genericGroup(forms[ability], ChampionMoves::AbilityEquipSlotOf[ability], group) : std::nullopt;
                        if (!cued) continue;
                        std::vector<HandAbilityEffect> added;
                        addAll(added, When::Start, std::nullopt);
                        for (auto& each : added)
                            found.cuedInHand.push_back({cued->cue, std::move(each.effect)});
                    }
                    for (const auto& support : supportForms)
                        addFor(support.slot, support.scripted, found.support[support.equip].firstPerson);

                    // Rows of this model whose systems a form's script spawns into the world along the aim, for everyone to see.
                    struct ScriptAimed {
                        std::string_view form;
                        std::string_view group;
                        When when;
                    };
                    static constexpr ScriptAimed ScriptAimedRows[] = {{"tgdeviceform_spacetime", "astro_ult_buildup", When::Start}, {"tgdeviceform_spacetime", "astro_ult", When::Fire}};
                    for (std::size_t ability = 0; ability < SlotValues.size(); ++ability) {
                        const auto aimed = std::find_if(std::begin(ScriptAimedRows), std::end(ScriptAimedRows), [&](const ScriptAimed& each) { return forms[ability] == each.form && group == each.group; });
                        if (aimed == std::end(ScriptAimedRows) || firstRanges[ability] <= 0) continue;
                        const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
                        for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                            const std::string name = nameOf(IntOf(system, "PSC_TEMPLATE_RES_ID"));
                            if (name.empty() || Lower(name) == "none") continue;
                            AbilityEffect added{{Effects::Intern(name), FloatOf(system, "SCALE", 1)}};
                            added.when = aimed->when;
                            added.aimedReach = firstRanges[ability];
                            found.bySlot[ability].push_back(added);
                        }
                    }
                }
                // A look read by its bot carries no champion name.
                const std::string_view champion = look.champion.empty() ? ChampionNames::FromPawnClassName(pawnName) : std::string_view(look.champion);
                for (const auto& talent : LocalAnticheat::DeviceCatalogue::Entries()) {
                    if (talent.category != "talent" || talent.champion != champion) continue;
                    const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", talent.id);
                    if (device.is_object() && Lower(nameOf(IntOf(device, "INVENTORY_CLASS_RES_ID"))).ends_with("tginvlistener_explosiveimpalerarrow")) found.blastTalent = talent.id;
                    if (device.is_object() && Lower(nameOf(IntOf(device, "FORM_CLASS_RES_ID"))).ends_with("tgdevice_dragonsfire")) found.burstTalent = talent.id;
                    const std::string& form = device.is_object() ? nameOf(IntOf(device, "DEVICE_FORM_CLASS_RES_ID")) : std::string();
                    if (form.empty()) continue;
                    const int marker = static_cast<int>(NumberIn(ReadDefaultsOfClass(call, form.substr(form.rfind('.') + 1), {"c_nwormholemarkerasmid"}), "c_nwormholemarkerasmid", 0));
                    if (!marker) continue;
                    std::map<int, std::string> groupNames;
                    const auto rows = EffectsOfAssembly(call, marker, 1, groupNames, swaps);
                    if (const auto alive = rows.whole.find(Effects::Role::Flight); alive != rows.whole.end())
                        for (const auto& row : alive->second)
                            if (row.mode <= 0) found.talentMarkers[talent.id].insert(found.talentMarkers[talent.id].end(), row.systems.begin(), row.systems.end());
                }
                found.kill = ReadKillLook(call, look);
                found.diesPlainly = pawnClass == "tgpawn_lazarus";
                const auto burstOf = [&](int fx) { return SystemsOfEffect(call, RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, fx))); };
                found.polymorphs = {{{burstOf(6675), burstOf(6674)}, {burstOf(10450), burstOf(10450)}}};
                return found;
            }

            // The weapon skin's item says which damage type its kills are shown by, and where it says none the body skin's
            // (ATgPawn::DeviceOnOverrideDamageType).
            static KillLook ReadKillLook(const Call& call, const Look& look) {
                constexpr int KillDamageType = 2081;
                constexpr const char* DamageTypes[] = {"TgDamageType_LegendaryWeaponSkin", "TgDamageType_GoldenWeaponSkin", "TgDamageType_BattleByteWeaponSkin", "TgDamageType_AnniversaryWeaponSkin"};
                KillLook kill;
                int type = 0;
                for (const int item : {look.weaponSkin, look.skin}) {
                    const Json row = item > 0 && !type ? RowOf(call, "DATA_SET_ITEMS", "ITEM_ID", item) : Json();
                    if (!row.is_object()) break;
                    for (const auto& property : row.value("DATA_SET_ITEM_PROPS", Json::array()))
                        if (IntOf(property, "PROP_ID") == KillDamageType) type = static_cast<int>(FloatOf(property, "VALUE", 0));
                }
                if (type < 1 || type > static_cast<int>(std::size(DamageTypes))) return kill;
                const auto defaults = ReadDefaultsOfClass(call, DamageTypes[type - 1], {"m_ndeathspecialfxid", "m_fhideafterdeathseconds"});
                kill.hiddenAfter = NumberIn(defaults, "m_fhideafterdeathseconds", 0);
                const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", static_cast<int>(NumberIn(defaults, "m_ndeathspecialfxid", 0)));
                if (!special.is_object()) return kill;
                kill.overlay = OverlayOfEffect(call, special);
                kill.systems = SystemsOfEffect(call, special);
                return kill;
            }

            void LoadAbilityEffects(const Call& call, const Look& look, unsigned generation) {
                if (!Current(generation)) return;
                auto effects = Baked::Kept<AbilityEffects>(Baked::Key("ability effects", look), [&](AbilityEffects& read) {
                    try {
                        read = ReadAbilityEffectRows(call, look);
                    } catch (const std::exception&) {
                    }
                });
                std::scoped_lock lock(mutex_);
                if (generation == generation_) abilityEffects_[look] = std::move(effects);
            }

            // The effect group's origin is a display group such as FXORIGIN_Head, which the champion's NoGeo assembly turns
            // into a socket. A system with its own origin goes there instead. CameraEffect1pOnly and the like are the
            // owner's screen.
            StatusLooks ReadStatusLooksOf(const Call& call, int group) {
                OpenTables(call);
                StatusLooks looks;
                StatusLook& look = looks.plain;
                const Json row = RowOf(call, "DATA_SET_EFFECT_GROUPS", "EFFECT_GROUP_ID", group);
                if (!row.is_object()) return looks;
                constexpr int NoCategory = 302;
                look.category = IntOf(row, "CATEGORY_VALUE_ID");
                look.behavior = IntOf(row, "BEHAVIOR_CATEGORY_VALUE_ID");
                if (look.behavior == 0 || look.behavior == NoCategory) look.behavior = look.category;
                constexpr int VisibleThroughWalls = 1707, Dazed = 1433, Stasis = 1051, HealingTaken = 1056;
                const bool usersOwn = std::ranges::find(UsersGroups, IntOf(row, "EFFECT_GROUP_TYPE_VALUE_ID")) != UsersGroups.end();
                const Json effects = row.value("DATA_SET_EFFECTS", Json::array());
                look.cutsHealing = !effects.empty() && IntOf(effects.front(), "PROP_ID") == HealingTaken;
                // The properties TgDevice.CanDeviceFireNow asks the pawn about.
                static constexpr std::array<std::pair<int, StatusLock>, 4> Locks{{{1023, LocksAbilities}, {303, LocksWeapon}, {338, LocksMovement}, {1523, LocksMovement}}};
                // Those ATgPawn::IsCrowdControlImmune goes by.
                static constexpr std::array ResistingControl{1417, 1796, 1894};
                for (const auto& effect : effects) {
                    if (FloatOf(effect, "BASE_VALUE", 0) <= 0) continue;
                    const int property = IntOf(effect, "PROP_ID");
                    for (const auto& [locking, lock] : Locks)
                        if (property == locking) look.locks |= lock;
                    if (property == VisibleThroughWalls) look.seenThroughWalls = true;
                    if (property == Dazed) look.dazes = true;
                    if (std::ranges::find(ResistingControl, property) != ResistingControl.end()) look.resistsControl = true;
                    if ((property == ForceThirdPerson && !usersOwn) || property == Stasis) look.forcesThirdPerson = true;
                }
                const int fx = IntOf(row, "TARGET_FX_ID");
                if (!fx) return looks;
                const auto nameOf = [&call](int resource) {
                    const Json named = resource ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource) : Json();
                    return named.is_object() ? TextOf(named, "NAME") : std::string();
                };
                const auto isCamera = [](const std::string& name) { return Lower(name).find("camera") != std::string::npos; };
                const std::string origin = nameOf(IntOf(row, "FX_DISPLAY_GROUP_RES_ID"));
                look.leavesScreenAtOnce = isCamera(origin);
                const auto addEffect = [&](int effect, StatusLook& shown) {
                    const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", effect);
                    for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                        const std::string own = nameOf(IntOf(system, "FX_DISPLAY_GROUP_RES_ID"));
                        const std::string name = nameOf(IntOf(system, "PSC_TEMPLATE_RES_ID"));
                        if (name.empty() || Lower(name) == "none") continue;
                        if (isCamera(origin) || isCamera(own) || Lower(name).find("_cam") != std::string::npos) {
                            shown.onScreen.push_back({Effects::Intern(name), FloatOf(system, "SCALE", 1)});
                            continue;
                        }
                        const auto isOrigin = [](const std::string& group) { return Lower(group).starts_with("fxorigin"); };
                        const std::string& first = isOrigin(own) && !isOrigin(origin) ? own : origin;
                        shown.systems.push_back({{Effects::Intern(name), FloatOf(system, "SCALE", 1)}, SocketNamed(first), name, Lower(first), isOrigin(own) ? Lower(own) : std::string()});
                    }
                    shown.overlay = OverlayOfEffect(call, special);
                };

                // The skins that swap this effect for one of their own (DATA_SET_SKIN_FX_XREF rows inside DATA_SET_SKINS).
                const auto uses = call("mcts.usages", {{"field", "FROM_FX_ID"}, {"value", fx}});
                for (const auto& use : uses.error.empty() ? uses.result.value("usages", Json::array()) : Json::array()) {
                    const Json path = use.value("path", Json::array());
                    if (path.size() < 2 || !path.back().is_array() || path.back().empty() || path.back()[0] != "DATA_SET_SKIN_FX_XREF") continue;
                    const Json swap = Ask(call, "mcts.rowFull", {{"path", path}});
                    Json skinPath = Json::array();
                    skinPath.push_back(path[0]);
                    const Json skin = Ask(call, "mcts.rowFull", {{"path", skinPath}});
                    const int id = IntOf(skin, "SKIN_ID");
                    const int swapped = IntOf(swap, "TO_FX_ID");
                    if (id > 0 && swapped > 0) addEffect(swapped, looks.bySkin.try_emplace(id, look).first->second);
                }
                addEffect(fx, look);
                return looks;
            }

            static std::string TgGamePackage() {
                return GameFiles::Utf8(Runtime::CookedFolder() / L"TgGame.upk");
            }

            // Read once, by the first read that needs it.
            const ScriptIndex* Scripts(const Call& call) {
                std::scoped_lock lock(readsMutex_);
                if (!scriptIndexRead_) {
                    scriptIndexRead_ = true;
                    scriptIndex_ = ReadScriptIndex(call, TgGamePackage());
                }
                return scriptIndex_ ? &*scriptIndex_ : nullptr;
            }
            ScriptedGroupSets ScriptedGroups(const Call& call, const std::string& formClass) {
                const std::string key = Lower(formClass);
                {
                    std::scoped_lock lock(readsMutex_);
                    if (const auto known = scriptedGroups_.find(key); known != scriptedGroups_.end()) return known->second;
                }
                const auto* scripts = Scripts(call);
                std::vector<std::string> chain;
                try {
                    ReadDefaultsOfClass(call, formClass, {}, &chain);
                } catch (const std::exception&) {
                    // The form's own script is still read.
                }
                if (chain.empty()) chain.push_back(key);
                auto groups = scripts ? ReadScriptedGroups(call, TgGamePackage(), *scripts, chain) : ScriptedGroupSets();
                // Native code turns this one on, on her body and her hands (UTgDeviceForm_ImaniInhandFire::Tick).
                if (key == "tgdeviceform_imaniinhandfire") groups.worn["imanifirecharge"] = groups.held["imanifirecharge"] = AbilityEffect::When::Full;
                std::scoped_lock lock(readsMutex_);
                return scriptedGroups_.try_emplace(key, std::move(groups)).first->second;
            }

            // What the weapon actor of a held device's class (TgDevice.m_WeaponMeshActorClass) turns on for good.
            SetupGroups WeaponSetupGroups(const Call& call, const Json& device) {
                std::string actor;
                try {
                    const auto values = ReadClassDefaults(call, IntOf(device, "FORM_CLASS_RES_ID"), {"m_weaponmeshactorclass"});
                    const auto found = values.find("m_weaponmeshactorclass");
                    const std::string path = found != values.end() && found->second.is_object() ? found->second.value("path", std::string()) : std::string();
                    actor = Lower(path.substr(path.rfind('.') + 1));
                } catch (const std::exception&) {
                    return {};
                }
                if (actor.empty() || actor == "none") return {};
                {
                    std::scoped_lock lock(readsMutex_);
                    if (const auto known = setupGroups_.find(actor); known != setupGroups_.end()) return known->second;
                }
                const auto* scripts = Scripts(call);
                std::vector<std::string> chain;
                try {
                    ReadDefaultsOfClass(call, actor, {}, &chain);
                } catch (const std::exception&) {
                    // The actor's own script is still read.
                }
                if (chain.empty()) chain.push_back(actor);
                auto groups = scripts ? ReadSetupGroups(call, TgGamePackage(), *scripts, chain) : SetupGroups();
                std::scoped_lock lock(readsMutex_);
                return setupGroups_.try_emplace(actor, std::move(groups)).first->second;
            }

            // Several bots share a pawn class, as practice targets and event variants. The
            // champion's own is the one its skins belong to.
            int DefaultBot(const Call& call, const std::string& champion) {
                std::map<int, int> championBots;
                {
                    std::scoped_lock lock(readsMutex_);
                    if (championBots_.empty()) {
                        std::map<int, int> skinsOfBot;
                        for (const auto& row : RowsOf(call, "DATA_SET_SKINS"))
                            ++skinsOfBot[IntOf(row.at(1), "REF_BOT_ID")];
                        std::map<int, int> mostSkins;
                        for (const auto& row : RowsOf(call, "DATA_SET_BOTS")) {
                            const auto& bot = row.at(1);
                            const int id = IntOf(bot, "BOT_ID"), pawnClass = IntOf(bot, "PAWN_CLASS_RES_ID"), skins = skinsOfBot[id];
                            if (!IntOf(bot, "CORE_ASM_ID") || !IntOf(bot, "BODY_ASM_ID")) continue;
                            if (!championBots_.contains(pawnClass) || skins > mostSkins[pawnClass]) {
                                championBots_[pawnClass] = id;
                                mostSkins[pawnClass] = skins;
                            }
                        }
                    }
                    championBots = championBots_;
                }
                for (const auto& entry : ChampionNames::kPawnChampions) {
                    if (entry.champion != champion) continue;
                    const std::string name = "TgGame." + std::string(entry.pawnClass);
                    for (const auto& row : RowsOf(call, "DATA_SET_RESOURCES", name.c_str())) {
                        if (Lower(row.at(1).value("NAME", std::string())) != Lower(name)) continue;
                        if (const auto bot = championBots.find(IntOf(row.at(1), "RES_ID")); bot != championBots.end()) return bot->second;
                    }
                }
                return 0;
            }

            // What a pawn class's defaults say of a pawn its owner possesses, none for any other class.
            static std::optional<Model::Possessed> PossessedOf(const Call& call, const Json& bot) {
                try {
                    const auto values = ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_flockedfov", "m_fmincamerarotationpitch", "m_fmaxcamerarotationpitch"});
                    if (const float fieldOfView = NumberIn(values, "m_flockedfov", 0); fieldOfView > 0) return Model::Possessed{fieldOfView, NumberIn(values, "m_fmincamerarotationpitch", 0), NumberIn(values, "m_fmaxcamerarotationpitch", 0)};
                } catch (const std::exception&) {
                }
                return std::nullopt;
            }

            // The bot the ultimate device's fire mode makes for the champion to possess, 0 for none.
            static int PossessedBot(const Call& call, const Json& bot) {
                constexpr int UltimateSlot = 198;
                for (const auto& entry : bot.value("DATA_SET_BOT_DEVICES", Json::array())) {
                    if (IntOf(entry, "SLOT_USED_VALUE_ID") != UltimateSlot) continue;
                    const Json device = RowOf(call, "DATA_SET_DEVICES", "DEVICE_ID", IntOf(entry, "DEVICE_ID"));
                    for (const auto& mode : device.is_object() ? device.value("DATA_SET_DEVICE_MODES", Json::array()) : Json::array()) {
                        const int made = IntOf(mode, "BOT_ID");
                        const Json row = made > 0 ? RowOf(call, "DATA_SET_BOTS", "BOT_ID", made) : Json();
                        if (row.is_object() && PossessedOf(call, row)) return made;
                    }
                }
                return 0;
            }

            // The assembly whose mesh takes the body's place as they die, 0 for none (ATgPawn_Lazarus::ShouldUseDeathMesh).
            static int DeathBodyOf(const Call& call, const Json& bot, int skin) {
                constexpr std::array Skins = {19431, 19955, 19956, 20174, 23942};
                if (std::ranges::find(Skins, skin) == Skins.end()) return 0;
                return static_cast<int>(NumberIn(ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"m_ndeathmeshasmid"}), "m_ndeathmeshasmid", 0));
            }

            ModelFiles ReadModelFiles(const Call& call, const Look& look, unsigned generation, const Limits& limits) {
                OpenTables(call);
                if (look.champion == AssemblyMarker) return ReadAssemblyModelFiles(call, WornAssembly(call, WornAssembly(call, look.profile, look.skin), look.weaponSkin), generation, limits);
                const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                if (bot.is_null()) throw std::runtime_error("No such champion.");
                if (look.lobby) return ReadLobbyModelFiles(call, look, bot, generation, limits);
                const Json skeleton = SkeletonOf(call, bot);
                if (skeleton.is_null()) return ReadRestingModelFiles(call, bot, generation, limits);
                const Json sets = skeleton.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array());
                const auto set = sets.empty() ? std::nullopt : FindResource(call, IntOf(sets[0], "ANIM_SET_RES_ID"), "AnimSet");
                if (!set) throw std::runtime_error("This champion's clips were not found.");

                const int deathBody = DeathBodyOf(call, bot, look.skin);
                const auto mesh = FindWornMesh(call, look.inPieces && deathBody ? deathBody : IntOf(bot, "BODY_ASM_ID"), look.skin);
                if (!mesh) throw std::runtime_error("This champion's model was not found.");

                ModelFiles files;
                files.model = std::make_shared<Model>();
                files.model->fallsToPieces = deathBody > 0;
                files.model->scale = skeleton.value("SCALE", 1.0f);
                files.model->halfHeight = skeleton.value("COLLISION_HEIGHT", 0.0f);
                files.model->radius = skeleton.value("COLLISION_RADIUS", 0.0f);
                files.model->ahead = FloatOf(skeleton, "TRANSLATION_X", 0);
                files.model->possessed = PossessedOf(call, bot);
                files.model->possessedBot = PossessedBot(call, bot);
                files.mesh = *mesh;
                if (!Has(bodies_, *mesh, generation, BodyKept(*mesh, limits))) files.body = ReadMesh(call, *mesh, limits.lod, limits.textures.largest);
                try {
                    const Json held = HeldDevice(call, bot, ThirdPersonModel);
                    files.heldDevice = IntOf(held.is_object() ? held : HeldDevice(call, bot, FirstPersonModel), "DEVICE_ID");
                    LoadHeldWeapon(call, files.heldDevice, look, generation);
                    if (held.is_object()) files.weapon = FindWornMesh(call, IntOf(held, ThirdPersonModel), look.weaponSkin);
                    if (files.weapon && !Has(bodies_, *files.weapon, generation, BodyKept(*files.weapon, limits))) files.held = ReadMesh(call, *files.weapon, limits.lod, limits.textures.largest);
                } catch (const std::exception&) {
                    files.weapon.reset();
                }
                // A weapon mesh holds its muzzle sockets, while the champion's skeleton mesh holds sockets on the body or offhand.
                if (files.weapon) files.model->sockets = AlignedSockets(call, *files.weapon, *mesh);
                if (const auto coreMesh = FindResource(call, IntOf(skeleton, "MESH_RES_ID"), "SkeletalMesh")) {
                    files.model->sockets.merge(AlignedSockets(call, *coreMesh, *mesh));
                    call("package.close", {{"path", coreMesh->package}});
                }
                if (!Has(clips_, std::pair(*mesh, files.weapon), generation, ClipsKept(*mesh, files.weapon, limits))) files.clips = ReadClips(call, *set, *mesh);
                try {
                    const auto values = ReadClassDefaults(call, IntOf(bot, "PAWN_CLASS_RES_ID"), {"c_nkingbombmeshid", "m_ndefaultbombpropid"});
                    // The props Betty's bomb bags throw (TgPawn_BombQueen.InitBombProps), worn by her skin: their mesh is invisible,
                    // and what shows is the effect they turn on as they fly and the one they go off with (TgBombBagBombProp.Explode).
                    if (const auto prop = values.find("m_ndefaultbombpropid"); prop != values.end() && prop->second.is_number() && prop->second.get<int>() > 0) {
                        const Json row = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, prop->second.get<int>(), look.skin));
                        if (row.is_object()) {
                            const auto swaps = SkinEffectSwaps(call, look);
                            files.model->bagBombFlight = GroupSystems(call, row, "proponactivate", swaps);
                            files.model->bagBombBlast = GroupSystems(call, row, "bettybagexplode", swaps);
                        }
                    }
                    const auto found = values.find("c_nkingbombmeshid");
                    const int ultAsm = found != values.end() && found->second.is_number() ? found->second.get<int>() : 0;
                    if (ultAsm > 0) {
                        Json ultRow = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, ultAsm, look.skin));
                        if (!ultRow.is_object()) ultRow = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", ultAsm);
                        const Json ultSets = ultRow.is_object() ? ultRow.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()) : Json::array();
                        files.ultMesh = FindWornMesh(call, ultAsm, look.skin);
                        if (files.ultMesh && !ultSets.empty()) files.ultSet = FindResource(call, IntOf(ultSets[0], "ANIM_SET_RES_ID"), "AnimSet");
                        if (files.ultMesh && files.ultSet) {
                            if (!Has(bodies_, *files.ultMesh, generation, BodyKept(*files.ultMesh, limits))) files.ultBody = ReadMesh(call, *files.ultMesh, limits.lod, limits.textures.largest);
                            if (!Has(clips_, std::pair(*files.ultMesh, std::optional<Found>{}), generation, ClipsKept(*files.ultMesh, std::nullopt, limits))) files.ultClips = ReadClips(call, *files.ultSet, *files.ultMesh);
                            PackageFiles packages;
                            files.ultScales = ReadClipScales(packages, *files.ultSet, FindResource(call, IntOf(ultRow, "ANIM_TREE_RES_ID"), "AnimTree"), {look.skin, look.weaponSkin});
                        } else {
                            files.ultMesh.reset();
                            files.ultSet.reset();
                        }
                    }
                } catch (const std::exception&) {
                    files.ultMesh.reset();
                    files.ultSet.reset();
                }
                // Betty's pawn natively hangs her rocket (assembly 12108, worn by her skin) on this socket for her ultimate.
                constexpr int BettyRocketAssembly = 12108;
                if (const std::string pawnClass = Lower(ResourceName(call, IntOf(bot, "PAWN_CLASS_RES_ID"))); pawnClass.ends_with("tgpawn_bombqueen") && files.model->sockets.contains("wso_ult_01"))
                    if (const auto rocket = FindWornMesh(call, BettyRocketAssembly, look.skin)) {
                        files.ride = ReadPieceMesh(call, *rocket, true);
                        if (!files.ride.empty()) files.model->ultimateRideSocket = "wso_ult_01";
                    }
                files.tree = {IntOf(skeleton, "ANIM_TREE_RES_ID"), set};
                // The tool keeps open whatever it read, and a match's worth adds up to gigabytes.
                call("package.close", {{"path", mesh->package}});
                if (files.weapon) call("package.close", {{"path", files.weapon->package}});
                if (files.ultMesh) call("package.close", {{"path", files.ultMesh->package}});
                if (files.ultSet) call("package.close", {{"path", files.ultSet->package}});
                call("package.close", {{"path", set->package}});
                return files;
            }

            // A deployable's or projectile's skinned assembly with its anim set's clips, or at rest without a set as the payload's
            // ghost, at the scale of the assembly and its tree's control, as Bomb King's Grumpy Bomb's 2.7, its origin at its feet.
            ModelFiles ReadAssemblyModelFiles(const Call& call, int id, unsigned generation, const Limits& limits) {
                const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", id);
                // One dressed in an effect's material is drawn in it by an overlay (PieceLook::overlay) alone.
                const auto mesh = !assembly.is_object() ? std::nullopt : DressedInEffect(call, assembly) ? FindResource(call, IntOf(assembly, "MESH_RES_ID"), "SkeletalMesh") : FindDressedMesh(call, assembly);
                const Json sets = assembly.is_object() ? assembly.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()) : Json::array();
                const auto set = sets.empty() ? std::nullopt : FindResource(call, IntOf(sets[0], "ANIM_SET_RES_ID"), "AnimSet");
                if (!mesh || (!set && !sets.empty())) throw std::runtime_error("This model or its clips were not found.");
                ModelFiles files;
                files.model = std::make_shared<Model>();
                files.model->scale = FloatOf(assembly, "SCALE", 1) * ReadTreeScale(call, IntOf(assembly, "ANIM_TREE_RES_ID"));
                files.model->halfHeight = FloatOf(assembly, "COLLISION_HEIGHT", 0);
                files.model->radius = FloatOf(assembly, "COLLISION_RADIUS", 0);
                files.mesh = *mesh;
                files.assembly = true;
                files.resting = !set;
                files.arrival = ReadArrival(call, assembly);
                try {
                    PackageFiles packages;
                    if (const auto tree = FindResource(call, IntOf(assembly, "ANIM_TREE_RES_ID"), "AnimTree")) files.faced = ReadFacedPlace(packages, *tree);
                    if (set) files.clipSettings = ReadClipSettings(packages, *set);
                } catch (const std::exception&) {
                    // It then faces as its actor does and keeps its materials' own settings.
                }
                if (!Has(bodies_, *mesh, generation, BodyKept(*mesh, limits))) files.body = ReadMesh(call, *mesh, limits.lod, limits.textures.largest);
                if (set && !Has(clips_, std::pair(*mesh, std::optional<Found>{}), generation, ClipsKept(*mesh, std::nullopt, limits))) files.clips = ReadClips(call, *set, *mesh);
                call("package.close", {{"path", mesh->package}});
                if (set) call("package.close", {{"path", set->package}});
                return files;
            }

            // The champion as their lobby shows them. The lobby assembly is the one the skin wears in place of the core's
            // preview, or that preview itself, and its clip set is the one holding the intro.
            ModelFiles ReadLobbyModelFiles(const Call& call, const Look& look, const Json& bot, unsigned generation, const Limits& limits) {
                const Json core = SkeletonOf(call, bot);
                const int preview = core.is_object() ? IntOf(core, "PREVIEW_ASM_ID") : 0;
                if (!preview) throw std::runtime_error("This champion has no lobby model.");
                Json lobby = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, preview, look.skin));
                if (!lobby.is_object() || !IntOf(lobby, "ANIM_TREE_RES_ID")) lobby = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", preview);
                const auto tree = lobby.is_object() ? FindResource(call, IntOf(lobby, "ANIM_TREE_RES_ID"), "AnimTree") : std::nullopt;
                if (!tree) throw std::runtime_error("This champion's lobby tree was not found.");

                ModelFiles files;
                std::optional<Found> set;
                std::vector<ClipGroup> clipGroups;
                {
                    PackageFiles packages;
                    files.lobbyClips = ReadLobbyClips(FileOf(packages, tree->package), *tree);
                    // The last set holding a clip is the one played (SkeletalMeshComponent.FindAnimSequence looks from the end).
                    const Json sets = lobby.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array());
                    for (auto entry = sets.rbegin(); entry != sets.rend(); ++entry) {
                        set = FindResource(call, IntOf(*entry, "ANIM_SET_RES_ID"), "AnimSet");
                        if (set && !files.lobbyClips.first.empty() && HoldsClip(FileOf(packages, set->package), *set, files.lobbyClips.first)) break;
                        set.reset();
                    }
                    if (set) clipGroups = ReadClipGroups(packages, *set, std::array{files.lobbyClips.first, files.lobbyClips.second});
                }
                if (!set) throw std::runtime_error("This champion's lobby intro was not found.");

                const auto previewOf = [&call](int assembly, int skin) {
                    const Json row = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", WornAssembly(call, assembly, skin));
                    return row.is_object() ? IntOf(row, "PREVIEW_ASM_ID") : 0;
                };
                // A lobby mesh unlike the worn one, so that its clips are never taken for the match model's.
                const auto lobbyMesh = [&](int assembly, int skin) -> std::optional<Found> {
                    const int shown = previewOf(assembly, skin);
                    return shown ? FindMesh(call, shown) : std::nullopt;
                };
                // A lobby model is shown after its match, whose package the game has loaded by then: a custom skin's images
                // are often changed there alone.
                const auto matchPackage = [&](int assembly, int skin) -> std::string {
                    if (!GameFiles::AnyChangedByMods()) return {};
                    const auto worn = FindWornMesh(call, assembly, skin);
                    return worn && GameFiles::ChangedByMod(worn->package) ? worn->package : std::string();
                };
                int heldModel = 0;
                const auto mesh = lobbyMesh(IntOf(bot, "BODY_ASM_ID"), look.skin);
                if (!mesh) throw std::runtime_error("This champion's lobby model was not found.");
                files.model = std::make_shared<Model>();
                files.model->scale = FloatOf(lobby, "SCALE", 1);
                files.model->halfHeight = FloatOf(core, "COLLISION_HEIGHT", 0);
                files.mesh = *mesh;
                files.matchBody = matchPackage(IntOf(bot, "BODY_ASM_ID"), look.skin);
                if (!Has(bodies_, *mesh, generation, BodyKept(*mesh, limits))) files.body = ReadMesh(call, *mesh, limits.lod, limits.textures.largest);
                try {
                    const Json held = HeldDevice(call, bot, ThirdPersonModel);
                    heldModel = held.is_object() ? IntOf(held, ThirdPersonModel) : 0;
                    if (heldModel) files.weapon = lobbyMesh(heldModel, look.weaponSkin);
                    if (files.weapon) files.matchWeapon = matchPackage(heldModel, look.weaponSkin);
                    if (!files.weapon && heldModel) files.weapon = FindWornMesh(call, heldModel, look.weaponSkin);
                    if (files.weapon && !Has(bodies_, *files.weapon, generation, BodyKept(*files.weapon, limits))) files.held = ReadMesh(call, *files.weapon, limits.lod, limits.textures.largest);
                } catch (const std::exception&) {
                    files.weapon.reset();
                }
                if (files.weapon) files.model->sockets = AlignedSockets(call, *files.weapon, *mesh);
                if (const auto skeletonMesh = FindResource(call, IntOf(lobby, "MESH_RES_ID"), "SkeletalMesh")) {
                    files.model->sockets.merge(AlignedSockets(call, *skeletonMesh, *mesh));
                    call("package.close", {{"path", skeletonMesh->package}});
                }
                if (!Has(clips_, std::pair(*mesh, files.weapon), generation, ClipsKept(*mesh, files.weapon, limits))) files.clips = ReadClips(call, *set, *mesh);
                files.tree = {IntOf(lobby, "ANIM_TREE_RES_ID"), set};
                // A skin's preview mostly lists no effect rows of its own, and then the base preview's stand, as the skin swaps them.
                const auto rowsOf = [&](int assembly, int skin) {
                    for (const int each : {previewOf(assembly, skin), previewOf(assembly, 0)}) {
                        const Json row = each ? RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", each) : Json();
                        if (row.is_object() && !row.value("DATA_SET_ASM_MESH_FXS", Json::array()).empty()) return row;
                    }
                    return Json();
                };
                const auto swaps = SkinEffectSwaps(call, look);
                for (const Json& row : {rowsOf(IntOf(core, "ASM_ID"), look.skin), rowsOf(IntOf(bot, "BODY_ASM_ID"), look.skin), heldModel ? rowsOf(heldModel, look.weaponSkin) : Json()}) {
                    for (const auto& effect : row.is_object() ? row.at("DATA_SET_ASM_MESH_FXS") : Json::array()) {
                        const std::string socket = Lower(ResourceName(call, IntOf(effect, "SOCKET_RES_ID")));
                        const std::string group = EffectGroupName(call, effect);
                        const auto byClip = std::find_if(clipGroups.begin(), clipGroups.end(), [&group](const ClipGroup& each) { return each.group == group; });
                        if (IntOf(effect, "SLOT_VALUE_ID") || !IntOf(effect, "FX_ID") || (group != "alwayson" && byClip == clipGroups.end()) || !files.model->sockets.contains(socket)) continue;
                        std::vector<Effects::Parameter> parameters;
                        if (byClip != clipGroups.end() && !byClip->parameter.empty()) parameters.push_back({byClip->parameter, byClip->value});
                        const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
                        for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                            const std::string name = ResourceName(call, IntOf(system, "PSC_TEMPLATE_RES_ID"));
                            if (!name.empty() && Lower(name) != "none") (group == "alwayson" ? files.model->lobbyEffects : files.model->lobbyIntroEffects).push_back({{Effects::Intern(name, parameters), FloatOf(system, "SCALE", 1)}, socket});
                        }
                    }
                }
                call("package.close", {{"path", mesh->package}});
                if (files.weapon) call("package.close", {{"path", files.weapon->package}});
                call("package.close", {{"path", set->package}});
                return files;
            }

            // A bot with no skeleton of its own whose body is still a skeletal mesh, as the payload: that body at rest.
            ModelFiles ReadRestingModelFiles(const Call& call, const Json& bot, unsigned generation, const Limits& limits) {
                const Json body = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", IntOf(bot, "BODY_ASM_ID"));
                const auto mesh = body.is_object() ? FindDressedMesh(call, body) : std::nullopt;
                if (!mesh) throw std::runtime_error("This champion has no skeleton.");
                ModelFiles files;
                files.model = std::make_shared<Model>();
                files.model->scale = body.value("SCALE", 1.0f);
                files.model->halfHeight = body.value("COLLISION_HEIGHT", 0.0f);
                files.model->radius = body.value("COLLISION_RADIUS", 0.0f);
                files.mesh = *mesh;
                files.resting = true;
                if (!Has(bodies_, *mesh, generation, BodyKept(*mesh, limits))) files.body = ReadMesh(call, *mesh, limits.lod, limits.textures.largest);
                call("package.close", {{"path", mesh->package}});
                return files;
            }

            // A mesh's sockets, which every look wearing it shares.
            MeshSockets SocketsOf(const Call& call, const Found& mesh) {
                {
                    std::scoped_lock lock(readsMutex_);
                    if (const auto known = meshSockets_.find(mesh); known != meshSockets_.end()) return known->second;
                }
                MeshSockets sockets;
                try {
                    sockets = ReadSockets(call, mesh);
                } catch (const std::exception&) {
                    // Its shots start where a weapon is about held.
                }
                std::scoped_lock lock(readsMutex_);
                return meshSockets_.try_emplace(mesh, std::move(sockets)).first->second;
            }

            // Each mesh's joints are read once.
            template<typename Read>
            JointAxes AxesOnce(std::map<Found, JointAxes>& known, const Found& mesh, const Read& read) {
                {
                    std::scoped_lock lock(readsMutex_);
                    if (const auto found = known.find(mesh); found != known.end()) return found->second;
                }
                JointAxes axes = read();
                std::scoped_lock lock(readsMutex_);
                return known.try_emplace(mesh, std::move(axes)).first->second;
            }

            JointAxes EngineAxesOf(const Found& mesh) {
                return AxesOnce(engineAxes_, mesh, [&] { return EngineJointAxes(mesh); });
            }

            // A mesh's sockets in terms of the joints of the clips exported against another mesh (or the same one). The game
            // hangs a held weapon on the body's bones of the same names, so it is the posed mesh's bind pose that counts for
            // both; a weapon's own often turns those bones another way.
            MeshSockets AlignedSockets(const Call& call, const Found& socketMesh, const Found& exportedMesh) {
                MeshSockets sockets = SocketsOf(call, socketMesh);
                if (sockets.empty()) return sockets;
                AlignSockets(sockets, EngineAxesOf(exportedMesh), AxesOnce(exportedAxes_, exportedMesh, [&] { return ExportedJointAxes(call, exportedMesh); }));
                return sockets;
            }

            HandFiles ReadHandFiles(const Call& call, const Look& look, unsigned generation, const Limits& limits) {
                const unsigned textureSize = limits.hands.largest;
                OpenTables(call);
                const Json bot = RowOf(call, "DATA_SET_BOTS", "BOT_ID", look.profile > 0 ? look.profile : DefaultBot(call, look.champion));
                if (bot.is_null()) throw std::runtime_error("No such champion.");
                const Json device = HeldDevice(call, bot, FirstPersonModel);
                if (device.is_null()) throw std::runtime_error("This champion holds nothing in first person.");
                const int heldAssembly = IntOf(device, FirstPersonModel), armsAssembly = IntOf(bot, "ARMS_ASM_ID");
                const Json assembly = RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", heldAssembly);
                if (assembly.is_null()) throw std::runtime_error("This champion's first-person model has no row.");

                // A few champions' first-person model is their arms, which either kind of skin can list.
                const bool armsApart = armsAssembly && armsAssembly != heldAssembly;
                const int heldSkin = armsApart || look.skin <= 0 ? look.weaponSkin : look.skin;
                const auto held = FindWornMesh(call, heldAssembly, heldSkin);
                if (!held) throw std::runtime_error("This champion's first-person model was not found.");

                // The skin's own assembly lists its champion's clip set and then any of its own, as Bewitching Evie's reload.
                const auto setsOf = [&call](const Json& row) {
                    std::vector<Found> sets;
                    for (const auto& entry : row.is_object() ? row.value("DATA_SET_ASM_MESH_ANIM_SETS", Json::array()) : Json::array())
                        if (auto set = FindResource(call, IntOf(entry, "ANIM_SET_RES_ID"), "AnimSet")) sets.push_back(std::move(*set));
                    return sets;
                };
                const int wornAssembly = WornAssembly(call, heldAssembly, heldSkin);
                auto sets = wornAssembly == heldAssembly ? std::vector<Found>() : setsOf(RowOf(call, "DATA_SET_ASSEMBLY_MESHES", "ASM_ID", wornAssembly));
                if (sets.empty()) sets = setsOf(assembly);
                if (sets.empty()) throw std::runtime_error("This champion's first-person clips were not found.");
                const auto arms = armsApart ? FindWornMesh(call, armsAssembly, look.skin) : std::nullopt;
                if (armsApart && !arms) throw std::runtime_error("This champion's arms were not found.");

                HandFiles files;
                files.hands = std::make_shared<Hands>();
                files.held = *held;
                files.arms = arms;
                files.onDemand = AccursedArmSlotOf(call, bot, look);
                // A held model with an on-demand slot is baked for each look, as the skin picks the slot's material.
                if ((!arms && files.onDemand) || !Has(handBodies_, arms ? *arms : *held, generation, HandBodyKept(arms ? *arms : *held, limits))) files.armsFile = ReadHandMesh(call, arms ? *arms : *held, textureSize);
                if (arms && (files.onDemand || !Has(handBodies_, *held, generation, HandBodyKept(*held, limits)))) files.heldFile = ReadHandMesh(call, *held, textureSize);
                if (files.onDemand) AddFormedSlots(call, *files.onDemand, *held, Glb::MaterialNames(arms ? files.heldFile : files.armsFile));
                if (!Has(handClips_, std::pair(*held, arms), generation, HandClipsKept(*held, arms))) {
                    files.clipsFile = ReadClips(call, sets.front(), *held);
                    for (std::size_t each = 1; each < sets.size(); ++each)
                        files.clipsFile = Glb::WithAnimations(std::move(files.clipsFile), ReadClips(call, sets[each], *held));
                }
                files.tree = TreeOf(call, IntOf(assembly, "ANIM_TREE_RES_ID"), sets.front(), true, look);
                SpinWithDevices(call, bot, device, files.tree.slots.spinners);
                AssignPawnEvents(call, bot, files.tree.slots.deviceSlots);
                files.chargeSeconds = ChargeSecondsOf(device);
                files.supportChargeSeconds = ChargeSecondsOf(SupportDeviceOf(call, bot));
                files.abilityGunEquip = AbilityGunEquipOf(call, bot);
                files.playsBurstsOnce = PlaysBurstsOnceOf(call, bot);
                files.haltingDashes = HaltingDashesOf(call, bot);
                try {
                    PackageFiles packages;
                    files.kicks = ReadFromSets(packages, sets, [&](const Found& set) { return ReadCameraKicks(packages, set); });
                    if (const auto tree = FindResource(call, IntOf(assembly, "ANIM_TREE_RES_ID"), "AnimTree")) {
                        for (auto& kick : ReadTreeCameraKicks(packages, *tree))
                            files.kicks.push_back(std::move(kick));
                        files.hands->postureCameras = ReadPostureCameras(packages, *tree);
                    }
                    files.clipEffects = ReadFromSets(packages, sets, [&](const Found& set) { return ReadClipEffects(packages, set, look); });
                    files.clipSettings = ReadFromSets(packages, sets, [&](const Found& set) { return ReadClipSettings(packages, set); });
                } catch (const std::exception&) {
                    // The view then stays still on a shot, and clips start no effects and leave the materials as they are.
                }
                const auto swaps = SkinEffectSwaps(call, look);
                const auto resourceName = [&call](int resource) {
                    const Json row = resource ? RowOf(call, "DATA_SET_RESOURCES", "RES_ID", resource) : Json();
                    return row.is_object() ? TextOf(row, "NAME") : std::string();
                };
                const std::string pawnName = resourceName(IntOf(bot, "PAWN_CLASS_RES_ID"));
                const std::string pawnClass = Lower(pawnName.substr(pawnName.rfind('.') + 1));
                const auto setUp = WeaponSetupGroups(call, device);
                const Json shown = AssemblyWithEffects(call, wornAssembly);
                for (const auto& effect : shown.is_object() ? shown.value("DATA_SET_ASM_MESH_FXS", Json::array()) : Json::array()) {
                    const std::string group = Lower(resourceName(IntOf(effect, "DISPLAY_GROUP_RES_ID")));
                    const auto ammoShare = AmmoShareOf(group);
                    const auto when = ammoShare ? HeldWhen::AmmoAbove : HeldWhenOf(group, pawnClass, setUp.held);
                    if (IntOf(effect, "SLOT_VALUE_ID") || !when || !IntOf(effect, "FX_ID")) continue;
                    const Json special = RowOf(call, "DATA_SET_SPECIAL_FX", "FX_ID", SwappedEffect(swaps, IntOf(effect, "FX_ID")));
                    const std::string socket = Lower(resourceName(IntOf(effect, "SOCKET_RES_ID")));
                    for (const auto& system : special.is_object() ? special.value("DATA_SET_SPECIAL_FX_PSC", Json::array()) : Json::array()) {
                        const std::string name = resourceName(IntOf(system, "PSC_TEMPLATE_RES_ID"));
                        if (!name.empty() && Lower(name) != "none") files.hands->held.push_back({{{Effects::Intern(name), FloatOf(system, "SCALE", 1)}, socket}, *when, ammoShare.value_or(0)});
                    }
                }
                try {
                    files.hands->fieldOfView = ReadMeshFieldOfView(call, IntOf(device, "FORM_CLASS_RES_ID"));
                    constexpr float EveryDevicesDefault = 65;
                    const Json second = SupportDeviceOf(call, bot);
                    if (second.is_object() && second.value("IN_HAND_DEVICE_FLAG", std::string()) == "y")
                        if (const float lens = ReadMeshFieldOfView(call, IntOf(second, "FORM_CLASS_RES_ID")); lens != EveryDevicesDefault && lens != files.hands->fieldOfView) files.hands->swappedFieldOfView = lens;
                } catch (const std::exception&) {
                    // The default lens is still close.
                }
                files.hands->sockets = AlignedSockets(call, *held, *held);
                call("package.close", {{"path", held->package}});
                if (arms) call("package.close", {{"path", arms->package}});
                for (const Found& set : sets)
                    call("package.close", {{"path", set.package}});
                return files;
            }

            std::shared_ptr<const Hands> BakeHands(HandFiles& files, unsigned generation, const Limits& limits) {
                Hands& hands = *files.hands;
                const auto bake = [&](const Found& mesh, std::vector<std::uint8_t>& file, const std::optional<ChampionModel::ShownOnDemand>& onDemand) {
                    const auto read = [&] { return ChampionModel::BakeMesh(std::move(file), ChampionModel::MeshKind::Weapon, ShadingFrom(mesh), LookFrom(mesh, files.textures, files.materialQuality, files.skyLight), EngineAxesOf(mesh), onDemand); };
                    return onDemand ? read() : Shared(handBodies_, mesh, generation, HandBodyKept(mesh, limits), files.steady, read);
                };
                hands.arms = bake(files.arms ? *files.arms : files.held, files.armsFile, files.arms ? std::nullopt : files.onDemand);
                if (files.arms) hands.weapon = bake(files.held, files.heldFile, files.onDemand);
                constexpr int UltimateAbility = 3;
                if (files.onDemand) hands.onDemandAbility = UltimateAbility;
                // Against the mesh the set belongs to, whichever the arms then follow by their joints' names.
                hands.clips = Shared(handClips_, std::pair(files.held, files.arms), generation, HandClipsKept(files.held, files.arms), files.steady, [&] { return ChampionModel::BakeClips(std::move(files.clipsFile), *hands.arms, hands.weapon.get(), ChampionModel::Viewpoint::FirstPerson, UndrawnJoints(hands.sockets)); });
                hands.moves = ChampionMoves::FindHands(*hands.clips, files.tree.slots);
                hands.moves.tree.chargeSeconds = files.chargeSeconds;
                hands.moves.tree.supportChargeSeconds = files.supportChargeSeconds;
                hands.moves.tree.abilityGunEquip = files.abilityGunEquip;
                hands.moves.tree.playsBurstsOnce = files.playsBurstsOnce;
                hands.moves.tree.haltingDashes = files.haltingDashes;
                hands.moves.scales = ChampionMoves::FindScales(*hands.clips, files.tree.scales, hands.moves.abilities, {}, hands.moves.treePostures);
                // The pose hides a drone by whether it is out.
                std::erase_if(hands.moves.scales, [&](const auto& scale) { return scale.clip < 0 && std::ranges::any_of(hands.moves.drones, [&](const auto& drone) { return std::ranges::find(drone.own, scale.joint) != drone.own.end(); }); });
                ChampionMoves::FindSplits(hands.moves, *hands.clips, files.tree.slots);
                for (auto& [name, kick] : files.kicks) {
                    kick.clip = hands.clips->Find(name);
                    if (kick.clip >= 0) hands.kicks.push_back(std::move(kick));
                }
                for (auto& [name, effect] : files.clipEffects) {
                    effect.clip = hands.clips->Find(name);
                    if (effect.clip >= 0) hands.clipEffects.push_back(std::move(effect));
                }
                const ChampionModel::Body* const held = hands.weapon ? hands.weapon.get() : hands.arms.get();
                hands.clipSettings = FindClipSettings(*hands.clips, files.clipSettings, held, hands.weapon ? hands.arms.get() : nullptr);
                return files.hands;
            }

            // Skins share their champion's tree and clip set, but the tree's controls go by the skins.
            TreeFacts TreeOf(const Call& call, int tree, const Found& set, bool hands, const Look& look) {
                const std::tuple known(tree, look.skin, look.weaponSkin);
                {
                    std::scoped_lock lock(readsMutex_);
                    if (const auto found = trees_.find(known); found != trees_.end()) return found->second;
                }
                const Outfit worn{look.skin, look.weaponSkin};
                TreeFacts facts;
                std::optional<Found> where;
                try {
                    where = FindResource(call, tree, "AnimTree");
                } catch (const std::exception&) {
                }
                PackageFiles files;
                facts.slots = ReadTreeSlots(files, where, hands, worn);
                try {
                    AssignDeviceSlots(call, facts.slots);
                } catch (const std::exception&) {
                    facts.slots.deviceSlots.clear();
                }
                facts.scales = ReadClipScales(files, set, where, worn);
                if (!hands) facts.movementTurn = ReadMovementTurn(files, set, where);
                std::scoped_lock lock(readsMutex_);
                return trees_.try_emplace(known, std::move(facts)).first->second;
            }

            // A part looks share, from those in memory or else from what Baked keeps as `kept`, which then joins them.
            // Null for one in neither.
            template<typename Key, typename Part>
            std::shared_ptr<const Part> Known(std::map<Key, std::shared_ptr<const Part>>& known, const Key& key, unsigned generation, const std::string& kept) {
                {
                    std::scoped_lock lock(mutex_);
                    if (const auto found = known.find(key); found != known.end()) return found->second;
                }
                std::shared_ptr<const Part> part = Baked::Find<Part>(kept);
                if (!part) return nullptr;
                std::scoped_lock lock(mutex_);
                return generation == generation_ ? known.try_emplace(key, part).first->second : part;
            }

            template<typename Key, typename Part>
            bool Has(std::map<Key, std::shared_ptr<const Part>>& known, const Key& key, unsigned generation, const std::string& kept) {
                return Known(known, key, generation, kept) != nullptr;
            }

            template<typename Key, typename Part, typename Read>
            std::shared_ptr<const Part> Shared(std::map<Key, std::shared_ptr<const Part>>& known, const Key& key, unsigned generation, const std::string& kept, const Baked::Steady& steady, const Read& read) {
                {
                    std::scoped_lock lock(mutex_);
                    if (const auto found = known.find(key); found != known.end()) return found->second;
                }
                std::shared_ptr<const Part> baked = read();
                if (steady) Baked::Keep(kept, baked);
                std::scoped_lock lock(mutex_);
                if (generation == generation_) known[key] = baked;
                return baked;
            }

            ReadersMutex mutex_;
            std::map<Look, Loaded> entries_;
            std::map<Found, std::shared_ptr<const ChampionModel::Body>> bodies_; // Weapons too.
            std::map<std::pair<Found, std::optional<Found>>, std::shared_ptr<const ChampionModel::Clips>> clips_;
            std::map<WeaponKey, std::shared_ptr<const std::vector<ShotStyle>>> weapons_; // Null while being read.
            std::set<std::string> readAhead_; // Keys of reads asked for only ahead of need.
            std::set<WeaponKey> weaponsAhead_; // Those of weapons, whose effects wait too.
            std::map<Look, LoadedHands> hands_;
            std::map<Look, std::shared_ptr<const AbilityEffects>> abilityEffects_; // Null while being read.
            std::map<int, std::shared_ptr<const StatusLooks>> statusLooks_;                        // Null while being read.
            std::map<std::pair<int, float>, std::shared_ptr<const StatusLooks>> sizedStatusLooks_; // By group and character size.
            std::map<std::string, OverlayLook> overlays_;                   // By material path.
            bool shakesAsked_ = false;
            std::shared_ptr<const CameraShakes> shakes_; // Null while being read.
            // What the reads keep for each other, under readsMutex_: looked up and stored apart from reading, so
            // Release never waits on the tool. mutex_ is never taken while holding it.
            std::mutex readsMutex_;
            std::map<Found, MeshSockets> meshSockets_;
            std::map<Found, JointAxes> engineAxes_, exportedAxes_;
            // Apart from the third-person ones: the same file makes a finer mesh here.
            std::map<Found, std::shared_ptr<const ChampionModel::Body>> handBodies_;
            std::map<std::pair<Found, std::optional<Found>>, std::shared_ptr<const ChampionModel::Clips>> handClips_;
            std::map<int, std::shared_ptr<const DeviceView>> views_; // By device, null while being read.
            std::map<int, FireMode> fireModes_; // By ID, unknown while being read.
            unsigned generation_ = 0;
            Limits limits_;
            std::map<int, int> championBots_;                      // Pawn class resource to bot, under readsMutex_.
            std::map<std::tuple<int, int, int>, TreeFacts> trees_; // By tree resource, skin and weapon skin, under readsMutex_.
            // Device forms' scripted effect groups by lowercase class, under readsMutex_.
            std::map<std::string, ScriptedGroupSets> scriptedGroups_;
            // What weapon actors turn on for good by lowercase class, under readsMutex_.
            std::map<std::string, SetupGroups> setupGroups_;
            std::optional<ScriptIndex> scriptIndex_; // Set once under readsMutex_, then only read.
            bool scriptIndexRead_ = false;
            ClassCache classes_;                                                               // By projectile or device form class resource, under readsMutex_.
            std::map<std::pair<int, int>, std::shared_ptr<const ProjectileMesh>> projectiles_; // By row and worn assembly, null while being read.
            std::map<int, std::shared_ptr<const ProjectileMesh>> chains_;                      // By assembly, null while being read.
            std::map<Look, WornBody> wornBodies_;                                              // Once the look's model is ready.
            std::map<std::pair<Look, int>, std::shared_ptr<const Emote>> emotes_;              // By look and emote item, null while being read.
            std::map<Look, MatchIntro> matchIntros_;
            std::map<std::pair<Look, int>, std::shared_ptr<const Mount>> mounts_;                       // By look and mount skin, null while being read and when there is none.
            std::map<std::pair<Found, Found>, std::shared_ptr<const ChampionModel::Clips>> mountClips_; // By clip set and mesh.
            std::map<std::pair<Look, MountKind>, std::shared_ptr<const ChampionModel::Clips>> riderClips_;
            std::map<WornPiece, std::shared_ptr<const PieceLook>> deployables_, pets_;     // Null while being read.
            std::map<std::pair<int, int>, std::shared_ptr<const WallPillar>> wallPillars_; // By assembly and skin, null while being read.
        };

        // Never destroyed: waiting jobs point at it.
        Service& Instance() {
            static Service* service = new Service;
            return *service;
        }
    } // namespace

    void Request(std::span<const Look> looks) {
        Instance().Request(looks);
    }

    Loaded Read(const Look& look) {
        return Instance().Read(look);
    }

    Counts Count() {
        return Instance().Count();
    }

    void RequestShotStyles(std::span<const int> devices, GameFiles::Priority priority) {
        Instance().RequestWeapons(devices, priority);
    }

    void RequestAbilityShotStyles(std::span<const AbilityShots> shots, GameFiles::Priority priority) {
        Instance().RequestWeapons(shots, priority, true);
    }

    std::shared_ptr<const ShotStyle> ReadShotStyle(int device, int mode, const Look& shooter, int projectile, float radius) {
        return Instance().ReadShot(device, mode, shooter, projectile, radius);
    }

    FireMode ReadFireMode(int id) {
        return Instance().ReadFireMode(id);
    }

    std::shared_ptr<const ProjectileMesh> ReadProjectile(int projectile, int assembly) {
        return Instance().ReadProjectile(projectile, assembly);
    }

    std::shared_ptr<const ProjectileMesh> ReadChain(int assembly) {
        return Instance().ReadChain(assembly);
    }

    void RequestDeployables(std::span<const WornPiece> deployables, GameFiles::Priority priority) {
        Instance().RequestPieces(deployables, false, priority);
    }

    std::shared_ptr<const PieceLook> ReadDeployable(const WornPiece& deployable) {
        return Instance().ReadPiece(deployable, false);
    }

    void RequestWallPillar(int assembly, int skin, GameFiles::Priority priority) {
        Instance().RequestWallPillar(assembly, skin, priority);
    }

    std::shared_ptr<const WallPillar> ReadWallPillar(int assembly, int skin) {
        return Instance().ReadWallPillar(assembly, skin);
    }

    void RequestPets(std::span<const WornPiece> pets, GameFiles::Priority priority) {
        Instance().RequestPieces(pets, true, priority);
    }

    std::shared_ptr<const PieceLook> ReadPet(const WornPiece& pet) {
        return Instance().ReadPiece(pet, true);
    }

    void RequestHands(const Look& look, GameFiles::Priority priority) {
        Instance().RequestHands(look, priority);
    }

    LoadedHands ReadHands(const Look& look) {
        return Instance().ReadHands(look);
    }

    void RequestDeviceViews(std::span<const int> devices, GameFiles::Priority priority) {
        Instance().RequestDeviceViews(devices, priority);
    }

    std::shared_ptr<const DeviceView> ReadDeviceView(int device) {
        return Instance().ReadDeviceView(device);
    }

    void RequestStatusLooks(std::span<const int> groups, GameFiles::Priority priority) {
        Instance().RequestStatusLooks(groups, priority);
    }

    std::shared_ptr<const StatusLook> ReadStatusLook(int group, float characterSize, const Look& causer) {
        return Instance().ReadStatusLook(group, characterSize, causer);
    }

    bool SeenThroughWalls(int group) {
        return Instance().SeenThroughWalls(group);
    }

    bool ForcesThirdPerson(int group) {
        return Instance().ForcesThirdPerson(group);
    }

    StatusKind KindOfStatus(int group) {
        return Instance().KindOfStatus(group);
    }

    Look AssemblyLook(int assembly, int skin, int weaponSkin) {
        return {assembly, skin, weaponSkin, std::string(AssemblyMarker)};
    }

    void RequestOverlay(const std::string& material) {
        Instance().RequestOverlay(material);
    }

    OverlayLook ReadOverlay(const std::string& material) {
        return Instance().ReadOverlay(material);
    }

    void RequestCameraShakes() {
        Instance().RequestCameraShakes();
    }

    std::shared_ptr<const CameraShakes> ReadCameraShakes() {
        return Instance().ReadCameraShakes();
    }

    void RequestEmote(const Look& look, int emote, GameFiles::Priority priority) {
        Instance().RequestEmote(look, emote, priority);
    }

    std::shared_ptr<const Emote> ReadEmote(const Look& look, int emote) {
        return Instance().ReadEmote(look, emote);
    }

    void RequestMatchIntro(const Look& look, GameFiles::Priority priority) {
        Instance().RequestMatchIntro(look, priority);
    }

    MatchIntro ReadMatchIntro(const Look& look) {
        return Instance().ReadMatchIntro(look);
    }

    void RequestMount(const Look& look, int mountSkin, GameFiles::Priority priority) {
        Instance().RequestMount(look, mountSkin, priority);
    }

    std::shared_ptr<const Mount> ReadMount(const Look& look, int mountSkin) {
        return Instance().ReadMount(look, mountSkin);
    }

    void RequestAbilityEffects(const Look& look, GameFiles::Priority priority) {
        Instance().RequestAbilityEffects(look, priority);
    }

    std::shared_ptr<const AbilityEffects> ReadAbilityEffects(const Look& look) {
        return Instance().ReadAbilityEffects(look);
    }

    bool SetLimits(const Limits& limits) {
        return Instance().SetLimits(limits);
    }

    void Release() {
        Instance().Release();
    }
} // namespace MatchLedger::ChampionAssets
