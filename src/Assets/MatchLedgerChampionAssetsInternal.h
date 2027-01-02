#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Assets/MatchLedgerChampionAssets.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Model/MatchLedgerPellets.h"
#include "Support/MatchLedgerText.h"
#include "Support/MatchLedgerUpkQuery.h"
#include "src/Game/GamePackage.h"

namespace MatchLedger::ChampionAssets::Detail {

    using Json = nlohmann::json;
    using GameFiles::Call;
    using Text::Lower;
    using UpkQuery::Ask;
    using UpkQuery::ExtractExport;
    using UpkQuery::FindObject;
    using UpkQuery::FindResource;
    using UpkQuery::FloatOf;
    using UpkQuery::Found;
    using UpkQuery::IntOf;
    using UpkQuery::OpenTables;
    using UpkQuery::RowOf;
    using UpkQuery::RowsOf;
    using UpkQuery::TextOf;

    inline constexpr int TextureSize = 256;
    inline constexpr unsigned HandsTextureSize = 512;
    inline constexpr int ModestLevelOfDetail = 1;
    // No champion's name: AssemblyLook's, whose profile is the assembly.
    inline constexpr std::string_view AssemblyMarker = "#assembly";
    inline constexpr const char* ThirdPersonModel = "THIRD_PERSON_ASM_ID";
    inline constexpr const char* FirstPersonModel = "FIRST_PERSON_ASM_ID";
    inline constexpr const char* ClassChainKey = "@chain";
    // Property "Force 3P View (0/1)" of an effect group's effects.
    inline constexpr int ForceThirdPerson = 1654;
    // TgDevice's TGEGT_ groups applied to the user: buildup, while firing, pre-hit delay, active, while holding.
    inline constexpr int BuildupGroup = 262;
    inline constexpr int FiringGroup = 263;
    inline constexpr int PreHitGroup = 10455;
    inline constexpr std::array<int, 5> UsersGroups{BuildupGroup, FiringGroup, PreHitGroup, 11073, 15173};

    using ClassValues = std::map<std::string, Json>;
    using ClassCache = std::map<int, ClassValues>;
    using ChampionModel::Axes;
    using ChampionModel::JointAxes;

    struct ScriptIndex {
        std::vector<std::string> names;     // Lowercase.
        std::map<std::string, int> classes; // Device forms' and weapon actors' lowercase names to the tool's reference, one above the export.
        struct Function {
            std::size_t entry = 0;
            std::string name; // Lowercase.
        };

        std::multimap<int, Function> functions;                     // By the reference of the class they belong to.
        std::vector<bool> firstPerson, thirdPerson;                 // By export: its name ends in 1p or 3p, as m_WeaponMesh1P.
        std::set<std::int32_t> activates, deactivates, reactivates; // Names of MeshComponent's and TgPawn's FxActivateGroup family.
        std::int32_t formActivates = -1;                            // The name of TgDeviceForm.ActivateFxGroup.
    };

    struct ScriptedGroupSets {
        // On the champion and its third-person weapon; on the third-person weapon alone; on the first-person one.
        std::map<std::string, AbilityEffect::When> worn, weapon, held;
        // At each fire, on the champion and never on the held weapon (TgDeviceForm.ActivateFxGroup), with AbilityEffect::gun.
        std::map<std::string, std::uint8_t> formFires;
    };

    // Display groups a weapon actor's script turns on for good: on the third-person weapon; on the first-person one.
    struct SetupGroups {
        std::set<std::string, std::less<>> weapon, held;
    };

    struct AssemblyEffects {
        // The systems of an effect row, and the mesh socket it plays on by lowercase name, empty for none.
        struct Row {
            std::vector<Effects::Placed> systems;
            std::vector<Effects::Placed> screen; // A loop's camera systems, which go over the owner's screen.
            std::string socket;
            int mode = -1;        // The fire mode it shows for (DISPLAY_MODE), -1 for every one.
            bool slotted = false; // It names the device's slot.
            // The Tracer group, which the game flies to the shot's end on a projectile of its own, where TracerBeam is a
            // beam drawn at once (TgWeaponMeshActor.PlayTracerEffects).
            bool flies = false;
        };

        std::map<Effects::Role, Row> roles;
        // Every row of the muzzle, loop and flight roles, in the table's order.
        std::map<Effects::Role, std::vector<Row>> whole;
        std::vector<Row> ultimateFire; // Those of FireUlt, which Tyra's guns play in her ultimate in place of Fire.
        // Tracers lettered for the fire mode a weapon's script picks (TracerBeamA, TracerBeamB, ...), by letter, where the
        // weapon has no plain tracer.
        std::map<char, Row> modeTracers;
        // Muzzle flashes numbered for the fire mode in the same way (KinessaFireMode1, 2, ...), by number, and the ones her form
        // picks while her ultimate is in use (KinessaFireMode1_B).
        std::map<char, Row> modeFlashes, ultimateFlashes;
        // The hit and wall rows' _B groups, by those roles, which some projectiles' classes show instead.
        std::map<Effects::Role, Row> plainImpacts;
        // Flashes a weapon's form plays on every shot in place of the Fire group: MuzzleFlash as 'c' (Torvald, Seris),
        // and MuzzleFlashLeft and MuzzleFlashRight as 'l' and 'r' for a two-gun weapon (Ruckus).
        std::map<char, Row> formFlashes;
        // Generic1, which some projectiles' classes play as they fly in place of AlwaysOn (TgProj_FuriaQ's Pyre Strike,
        // turned off in its HideProjectile).
        std::optional<Row> generic1;

        struct MarkRow {
            std::vector<Effects::Decal> decals;
            bool slotted = false;
        };

        // The decals of the groups that show where a shot stops, each group's of its first row alone, as the game's FxGet
        // gives it, by lowercase name.
        std::map<std::string, MarkRow, std::less<>> marks;
    };

    // DATA_SET_BOT_DEVICES' slot value of a champion's weapon, and those of its abilities.
    inline constexpr int WeaponSlotValue = 221;
    constexpr std::array<int, 4> AbilitySlotValues = {996, 200, 199, 198};
    // Those of its other devices, each with its equip slot.
    constexpr std::array<std::pair<int, std::uint8_t>, 3> SupportSlots = {{{500, 12}, {502, 14}, {998, 18}}};
    // The equip slots whose keys set off Bomb King's bombs: his detonator's for the sticky ones
    // (TgDevice_BombKingInhand.ClientTriggerBombDetonation), and the poppy bomb's own (TgDevice_PoppyBomb.Use).
    inline constexpr std::uint8_t StickyBombSetOffBySlot = 16;
    inline constexpr std::uint8_t PoppyBombSetOffBySlot = 4;

    // A held model's rows for one device: the weapon's own are slot 221, the rest its owner's abilities' by their slot
    // value. Rows of no slot are everyone's. Each row shows the effect the shooter's skins swap it for.

    struct Owner {
        Json weapon;
        int slotValue = 0;
    };

    struct ProjectileTurn {
        float seconds = 0;
        bool flat = false;
        // A clip or a control of its tree turns its mesh in a way that isn't read: its longest side is taken to fly ahead.
        bool guessed = false;
    };

    struct DeployedClips {
        std::string intro, loop, outro;
    };

    struct ProjectileFiles {
        std::vector<std::uint8_t> mesh, image;
        float scale = 1;
        bool ownMesh = false;
        bool skinned = false;
        ProjectileTurn turn;
        int posed = 0;
        DeployedClips clips;
    };

    // Of the row's own assembly, or of the one given that a skin swaps it for.

    struct PieceFiles {
        std::shared_ptr<PieceLook> look;
        std::vector<std::uint8_t> body, barrier;
        std::vector<std::uint8_t> bodyImage, barrierImage; // An effect emitter's colour, for a mesh that isn't its own.
    };

    struct WallPillarFiles {
        std::shared_ptr<WallPillar> pillar;
        std::vector<std::uint8_t> mesh;
    };

    // The games's collision shapes and stand-ins draw nothing of their own: no mesh here, or one in an invisible material.

    using Members = std::map<std::string, PackageObjects::Property, std::less<>>;
    inline const PackageObjects::Property* Field(const Members& members, std::string_view name) {
        const auto found = members.find(name);
        return found == members.end() ? nullptr : &found->second;
    }

    inline float NumberIn(const PackageObjects::Property* property, float otherwise) {
        if (property && property->value.size() == sizeof(float)) std::memcpy(&otherwise, property->value.data(), sizeof(float));
        return otherwise;
    }

    inline int IntegerIn(const PackageObjects::Property* property, int otherwise) {
        std::int32_t value = otherwise;
        if (property && property->value.size() == sizeof(value)) std::memcpy(&value, property->value.data(), sizeof(value));
        return value;
    }

    inline bool FlagIn(const PackageObjects::Property* property, bool otherwise) {
        return property ? property->flag : otherwise;
    }

    // The export a reference names, -1 for none or one in another package.
    inline int ExportIn(const PackageObjects::Property* property) {
        std::int32_t reference = 0;
        if (property && property->value.size() == sizeof(reference)) std::memcpy(&reference, property->value.data(), sizeof(reference));
        return reference > 0 ? reference - 1 : -1;
    }

    // A package's objects read straight from the game's files, as the tool answers an aim offset node
    // alone with about a megabyte of text. Each object is read once.
    class PackageFile {
    public:
        struct Object {
            std::string className;
            PackageObjects::Bytes data;
            Members properties; // Their values point into data.
            // Elements of fixed-size arrays past the first, which are properties of their own under one name.
            std::vector<PackageObjects::Property> furtherElements;
            // Null for an element left at its default, which isn't stored.
            const PackageObjects::Property* Element(std::string_view name, int element) const {
                if (const auto first = properties.find(name); first != properties.end() && first->second.element == element) return &first->second;
                const auto found = std::find_if(furtherElements.begin(), furtherElements.end(), [&](const PackageObjects::Property& each) { return each.element == element && each.name == name; });
                return found == furtherElements.end() ? nullptr : &*found;
            }
        };

        explicit PackageFile(const std::string& path) : opened_(GameFiles::OpenPackage(std::filesystem::path(std::u8string(path.begin(), path.end())))), package_(opened_ ? *opened_ : throw std::runtime_error("A package could not be read.")) {}

        // Null for one that can't be read.
        const Object* At(int index) {
            if (index < 0 || static_cast<std::size_t>(index) >= package_.exports.size()) return nullptr;
            if (const auto known = objects_.find(index); known != objects_.end()) return known->second.get();
            const auto& entry = package_.exports[static_cast<std::size_t>(index)];
            auto object = std::make_unique<Object>();
            auto data = package_.ExportData(static_cast<std::size_t>(index));
            bool read = false;
            if (data) {
                object->data = std::move(*data);
                object->className = package_.ClassName(entry);
                read = PackageObjects::ReadObjectProperties(package_, entry, object->data, [&object](const PackageObjects::Property& property) {
                    if (!object->properties.try_emplace(property.name, property).second && property.element > 0) object->furtherElements.push_back(property);
                });
            }
            return (objects_[index] = read ? std::move(object) : nullptr).get();
        }

        std::string NameIn(const PackageObjects::Property* property) const {
            if (!property) return {};
            GamePackage::Reader reader(property->value);
            return package_.ReadName(reader);
        }

        // The full path of the object a reference names, in this package or imported, empty for none.
        std::string PathIn(const PackageObjects::Property* property) const {
            std::int32_t reference = 0;
            if (!property || property->value.size() != sizeof(reference)) return {};
            std::memcpy(&reference, property->value.data(), sizeof(reference));
            return PackageObjects::PathOf(package_, reference);
        }

        std::vector<std::string> NamesIn(const PackageObjects::Property* array) const {
            std::vector<std::string> names;
            if (!array) return names;
            GamePackage::Reader reader(array->value);
            const std::size_t count = reader.ReadSize();
            for (std::size_t i = 0; i < count && !reader.Failed(); ++i)
                names.push_back(package_.ReadName(reader));
            return names;
        }

        // A struct's members. None for one that can't be read.
        Members MembersOf(const PackageObjects::Property* structure) const {
            Members members;
            if (!structure) return members;
            GamePackage::Reader reader(structure->value);
            if (!PackageObjects::ReadProperties(package_, reader, [&members](const PackageObjects::Property& member) { members.try_emplace(member.name, member); })) members.clear();
            return members;
        }

        // Each element of an array of structs, as its members.
        void ForEachStruct(const PackageObjects::Property* array, const std::function<void(const Members&)>& visit) const {
            if (!array) return;
            GamePackage::Reader reader(array->value);
            const std::size_t count = reader.ReadSize();
            for (std::size_t i = 0; i < count && !reader.Failed(); ++i) {
                Members members;
                if (!PackageObjects::ReadProperties(package_, reader, [&members](const PackageObjects::Property& member) { members.try_emplace(member.name, member); })) return;
                visit(members);
            }
        }

        // The exports directly inside another whose class's name holds a word, without those that can't be read.
        std::vector<int> Inside(int outer, std::string_view classWord) {
            std::vector<int> found;
            for (std::size_t index = 0; index < package_.exports.size(); ++index)
                if (package_.exports[index].outerIndex == outer + 1 && package_.ClassName(package_.exports[index]).find(classWord) != std::string::npos && At(static_cast<int>(index))) found.push_back(static_cast<int>(index));
            return found;
        }

        const GamePackage::Package& Package() const {
            return package_;
        }

    private:
        std::shared_ptr<const GamePackage::Package> opened_;
        const GamePackage::Package& package_;
        std::map<int, std::unique_ptr<Object>> objects_;
    };

    // A tree and its clip set are often in one package.
    using PackageFiles = std::map<std::string, std::unique_ptr<PackageFile>>;
    inline PackageFile& FileOf(PackageFiles& files, const std::string& path) {
        auto& file = files[path];
        if (!file) file = std::make_unique<PackageFile>(path);
        return *file;
    }

    // What `read` finds by clip name in each of a model's clip sets, where a later set's clip takes the place of an
    // earlier one's of its name with all its notifies, as a skin's own first-person set does its champion's.
    template<typename Read>
    auto ReadFromSets(PackageFiles& files, const std::vector<Found>& sets, const Read& read) {
        decltype(read(sets.front())) found;
        for (const Found& set : sets) {
            PackageFile& file = FileOf(files, set.package);
            std::set<std::string> clips;
            for (const int sequence : file.Inside(set.index, "animsequence"))
                if (const auto* object = file.At(sequence)) clips.insert(file.NameIn(Field(object->properties, "sequencename")));
            std::erase_if(found, [&clips](const auto& each) { return clips.contains(each.first); });
            for (auto& each : read(set))
                found.push_back(std::move(each));
        }
        return found;
    }

    // A model's tree to read once the model is ready, and the clip set it plays.
    struct TreeJob {
        int tree = 0;
        std::optional<Found> set;
    };

    // A ready model's worn body and tree, which its emotes' clips are read against.
    struct WornBody {
        Found mesh;
        int tree = 0;
    };

    // What a model's tree and clip set say beyond the clips themselves.
    struct TreeFacts {
        ChampionMoves::TreeSlots slots;
        std::vector<ChampionMoves::ScaleNames> scales;
        ChampionMoves::MovementTurnNames movementTurn;
    };

    // ---- Defined in MatchLedgerChampionScripts.cpp ----
    std::optional<Found> FindMesh(const Call& call, int assembly);
    int WornAssembly(const Call& call, int assembly, int skin);
    int WornAssembly(const Call& call, int assembly, const Look& look);
    Json AssemblyWithEffects(const Call& call, int assembly);
    std::map<int, int> SkinEffectSwaps(const Call& call, const Look& look);
    std::optional<HeldWhen> HeldWhenOf(std::string_view group, std::string_view pawnClass, const std::set<std::string, std::less<>>& setUp);
    std::optional<float> AmmoShareOf(std::string_view group);
    int SwappedEffect(const std::map<int, int>& swaps, int fx);
    std::optional<Found> FindWornMesh(const Call& call, int assembly, int skin);
    Json HeldDevice(const Call& call, const Json& bot, const char* modelField);
    Json SupportDeviceOf(const Call& call, const Json& bot);
    std::uint8_t AbilityGunEquipOf(const Call& call, const Json& bot);
    bool PlaysBurstsOnceOf(const Call& call, const Json& bot);
    std::uint32_t HaltingDashesOf(const Call& call, const Json& bot);
    std::optional<ChampionModel::ShownOnDemand> AccursedArmSlotOf(const Call& call, const Json& bot, const Look& look);
    void AddFormedSlots(const Call& call, ChampionModel::ShownOnDemand& onDemand, const Found& held, std::span<const std::string> heldMaterials);
    std::string FormClassOf(const Call& call, const Json& device);
    // Tells the spinners that stand still which of the bot's devices spin them.
    void SpinWithDevices(const Call& call, const Json& bot, const Json& held, std::vector<ChampionMoves::SpinnerNames>& spinners);
    // Tells the slots that the bot's pawn plays at its own events which those are.
    void AssignPawnEvents(const Call& call, const Json& bot, std::vector<ChampionMoves::DeviceSlotNames>& slots);
    float ChargeSecondsOf(const Json& device);
    Json ObjectAt(const Call& call, const std::string& package, int index);
    std::optional<Json> Property(const Json& object, std::string_view name);
    std::map<std::string, Json> ReadDefaultsOfClass(const Call& call, const std::string& className, std::initializer_list<std::string_view> names, std::vector<std::string>* chain = nullptr);
    std::map<std::string, Json> ReadClassDefaults(const Call& call, int classResource, std::initializer_list<std::string_view> names, std::vector<std::string>* chain = nullptr);
    std::map<std::string, Json> ReadSubobjectDefaults(const Call& call, int classResource, std::string_view subobject, std::initializer_list<std::string_view> names);
    std::optional<std::array<float, 3>> ReadMountCameraOffset(const Call& call, int pawnClass, MountKind kind);
    float ReadMeshFieldOfView(const Call& call, int deviceClass);
    std::optional<ScriptIndex> ReadScriptIndex(const Call& call, const std::string& package);
    ScriptedGroupSets ReadScriptedGroups(const Call& call, const std::string& package, const ScriptIndex& index, std::span<const std::string> chain);
    SetupGroups ReadSetupGroups(const Call& call, const std::string& package, const ScriptIndex& index, std::span<const std::string> chain);
    std::optional<float> ReadScriptedFieldOfView(const Call& call, const std::string& package, const ScriptIndex& index, const std::string& formClass);
    std::optional<Pellets::Curve> ReadCurveSet(const Call& call, int curvesResource, std::string_view setClass, std::string_view curveName = "primarycurve");
    DeviceView ReadViewOfDevice(const Call& call, int deviceId, const std::function<std::optional<float>(const std::string&)>& scriptedFov);
    int MountAssemblyOf(const Call& call, const Json& bot);
    MeshSockets ReadSockets(const Call& call, const Found& mesh);
    std::string SocketJoint(const Call& call, const Found& mesh, const std::string& socket);
    std::optional<Found> FindRiderSet(const Call& call, const Json& bot, MountKind kind);
    MountKind KindOfSkeleton(std::string_view root);
    std::string RootJointName(const ChampionModel::Body& body);
    std::string RootJointName(const std::vector<std::uint8_t>& file);
    CameraShakes ReadCameraShakesOf(const Call& call);
    JointAxes EngineJointAxes(const Found& mesh);
    JointAxes ExportedJointAxes(const Call& call, const Found& mesh);
    void AlignSockets(MeshSockets& sockets, const JointAxes& engine, const JointAxes& exported);

    // ---- Defined in MatchLedgerChampionWeapons.cpp ----
    float NumberIn(const ClassValues& values, const char* name, float otherwise);
    bool FlagIn(const ClassValues& values, const char* name, bool otherwise);
    std::string NameIn(const ClassValues& values, const char* name);
    std::optional<std::array<float, 3>> VectorIn(const ClassValues& values, const char* name);
    // What sizes a projectile's model and what hangs on it: its row's scale, times its class's own where that sets one
    // (ATgProj_TigronChakram::SpawnClientEffects).
    float ProjectileScale(const Json& projectile, const ClassValues& projectileClass);
    AssemblyEffects EffectsOfAssembly(const Call& call, int assembly, float scale, std::map<int, std::string>& names, const std::map<int, int>& swaps = {}, int slotValue = WeaponSlotValue, std::string_view scriptTracer = {}, std::string_view loopGroup = "fireloop");
    // With a projectile, every mode that throws one throws that instead, as the device's GetProjectileIDOverride asks, and with a
    // radius its explosion has that one.
    std::vector<ShotStyle> ReadFireModes(const Call& call, int deviceId, ClassCache& classes, const Look& skins, const std::function<Owner()>& ownerOf = {}, int projectileOverride = 0, float radiusOverride = 0);
    FireMode FindFireMode(const Call& call, int id);

    // ---- Defined in MatchLedgerChampionPieces.cpp ----
    // The number of a sign by its name in the game's EDeployableOverlayIcon, in small letters.
    int OverlayIcon(std::string_view name);
    // The rows of a table, within others' or not, that hold this value in a field.
    std::vector<Json> RowsWith(const Call& call, const char* table, const char* field, int value);
    std::optional<ProjectileFiles> ReadProjectileFiles(const Call& call, int projectileId, int wornAssembly);
    std::shared_ptr<const ProjectileMesh> BakeProjectile(ProjectileFiles files);
    std::vector<std::uint8_t> ReadPieceMesh(const Call& call, const Found& mesh, bool textures = true);
    std::optional<ProjectileFiles> ReadChainFiles(const Call& call, int assembly);
    std::shared_ptr<const ProjectileMesh> BakeChain(ProjectileFiles files);
    std::string EffectGroupName(const Call& call, const Json& effect);
    std::vector<Effects::Placed> SystemsOfEffect(const Call& call, const Json& special);
    std::vector<Effects::Placed> GroupSystems(const Call& call, const Json& assembly, std::string_view group, const std::map<int, int>& swaps = {});
    std::string ResourceName(const Call& call, int resource);
    Found Dressed(const Call& call, Found mesh, const Json& assembly);
    std::optional<Found> FindDressedMesh(const Call& call, const Json& assembly);
    bool DressedInEffect(const Call& call, const Json& assembly);
    Json MaterialsOf(const Found& mesh);
    float ModeValue(const Json& mode, int propertyId);
    OverlayMaterials MaterialVersions(const Call& call, int group, const std::string& own);
    OverlayMaterials Lowered(OverlayMaterials materials);
    OverlayMaterials OverlayOfEffect(const Call& call, const Json& special);
    std::vector<Effects::Decal> DecalRowsOf(const Call& call, const Json& special);
    std::vector<Effects::Placed> DecalsOf(const Call& call, const Json& special);
    PieceFiles ReadDeployableFiles(const Call& call, const WornPiece& deployable);
    Json SkeletonOf(const Call& call, const Json& bot);
    PieceFiles ReadPetFiles(const Call& call, const WornPiece& pet);
    std::shared_ptr<const PieceMesh> BakePieceMesh(std::vector<std::uint8_t> file, const std::vector<std::uint8_t>& image, bool withImages);
    std::shared_ptr<const PieceLook> BakePiece(PieceFiles& files);
    WallPillarFiles ReadWallPillarFiles(const Call& call, int assembly, int skin);
    std::shared_ptr<const WallPillar> BakeWallPillar(WallPillarFiles& files);

    // ---- Defined in MatchLedgerChampionAnimTree.cpp ----
    // One of a tree node's children with its export and name.
    struct TreeChild {
        int index = -1; // -1 for an empty slot.
        std::string name;
    };

    std::vector<TreeChild> ChildrenOf(const PackageFile& file, const PackageFile::Object* node);

    // A direction node's clips clockwise from straight ahead, and the one it plays standing when it has one.
    struct DirectionClips {
        std::array<std::string, ChampionMoves::RunDirections> run;
        std::string standing;
    };

    DirectionClips DirectionClipsOf(const PackageFile& file, const PackageFile::Object& node);
    float ReadTreeScale(const Call& call, int treeResource);

    // A joint a tree turns towards a place of its own in the world (TgSkelCon_LookAt.DesiredTargetLocation).
    struct FacedPlace {
        std::string joint;
        std::array<float, 3> place{};
    };

    std::optional<FacedPlace> ReadFacedPlace(PackageFiles& files, const Found& tree);
    ProjectileTurn ReadProjectileTurn(const Call& call, const Json& assembly);
    std::pair<std::string, std::string> ReadIntroAndLoop(const Call& call, const Json& assembly);
    std::string ReadArrival(const Call& call, const Json& assembly);

    DeployedClips ReadDeployedClips(const Call& call, const Json& assembly);
    std::pair<std::string, std::string> ReadLobbyClips(PackageFile& file, const Found& tree);

    // What a champion wears, by which the gates of a tree let its skeletal controls through.
    struct Outfit {
        int skin = 0, weaponSkin = 0;
        int mountSkin = 0; // 0 on foot.
        MountKind mount = MountKind::Horse;
    };

    std::vector<ChampionMoves::ScaleNames> ReadClipScales(PackageFiles& files, const Found& set, const std::optional<Found>& tree, const Outfit& worn);
    ChampionMoves::MovementTurnNames ReadMovementTurn(PackageFiles& files, const Found& set, const std::optional<Found>& tree);
    ChampionMoves::PostureBlend ReadPostureBlend(PackageFile& file, const Found& tree, int posture);
    std::vector<ChampionMoves::ScaleNames> ReadRiderScales(PackageFiles& files, const Found& set, const Found& tree, const Outfit& worn);
    std::vector<std::pair<std::string, CameraKick>> ReadCameraKicks(PackageFiles& files, const Found& set);
    std::vector<std::pair<std::string, CameraKick>> ReadTreeCameraKicks(PackageFiles& files, const Found& tree);
    std::vector<PostureCamera> ReadPostureCameras(PackageFiles& files, const Found& tree);
    std::vector<std::pair<std::string, ClipEffect>> ReadClipEffects(PackageFiles& files, const Found& set, const Look& look);

    // A display group a clip turns on while it plays (TgAnimMetaData_DisplayGroupPSCParam, bActivateGroupOnRelevant), lowercase,
    // with the particle parameter it sets and that parameter's first key: Vivian's drones in her lobby clips, at DroneFade 1.
    struct ClipGroup {
        std::string group, parameter;
        float value = 0;
    };

    std::vector<ClipGroup> ReadClipGroups(PackageFiles& files, const Found& set, std::span<const std::string> clips);

    // A clip's ClipSetting as its set has it, by the names of its parameter and of the material it is for, lowercase: the one
    // in a slot of the mesh the clip plays on, or those found by name on that mesh and on the others the champion carries, all
    // of them where it names none.
    struct ClipSettingNames {
        std::string parameter;
        std::vector<std::pair<float, float>> keys;
        int slot = -1;
        std::string material;
        bool ownMesh = true, otherMeshes = false;
        std::string instead; // As ClipSetting's.
        std::vector<std::string> takesOver;
    };

    // Each clip's in the order the game goes through them.
    std::vector<std::pair<std::string, ClipSettingNames>> ReadClipSettings(PackageFiles& files, const Found& set);
    // Those that change something on either mesh: the one the clips play on, and what goes along with it.
    std::vector<ClipSetting> FindClipSettings(const ChampionModel::Clips& clips, std::span<const std::pair<std::string, ClipSettingNames>> names, const ChampionModel::Body* own, const ChampionModel::Body* other);
    // A bit for each slot of a device-slot node whose play a start of another slot of it is ignored over.
    unsigned YieldsTo(PackageFile& file, int nodeIndex, std::size_t slot);
    ChampionMoves::TreeSlots ReadTreeSlots(PackageFiles& files, const std::optional<Found>& found, bool hands, const Outfit& worn);
    void AssignDeviceSlots(const Call& call, ChampionMoves::TreeSlots& slots);

    // ---- Defined in MatchLedgerChampionBodyParts.cpp ----
    void ReadBodyPlays(PackageFile& file, const Found& tree, std::span<const int> slotNodes, ChampionMoves::TreeSlots& slots);
} // namespace MatchLedger::ChampionAssets::Detail
