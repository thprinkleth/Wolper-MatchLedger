#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include "Support/MatchLedgerImage.h"

namespace MatchLedger::ChampionLook {
    struct Look;
}

// A champion baked from its exported files into what drawing and posing need, about an eighth
// of their size. Baking is slow and belongs on a background thread. Posing is fast and safe on
// any thread, since baked data never changes.
namespace MatchLedger::ChampionModel {
    struct Vertex {
        float position[3];
        std::int8_t normal[4];
        float uv[2];
        std::uint8_t joints[4];
        std::uint8_t weights[4]; // Always add up to 255.
        // Along the image's u across the surface, and in w which side of it v goes: the bitangent is cross(normal, tangent) * w.
        std::int8_t tangent[4];
        // The mesh's second texture coordinates as halves, or its first again when it has one set, as the engine repeats
        // them: Androxus's dragon forms along them.
        std::uint16_t secondUv[2];
    };

    void KeptAsBytes(Vertex*);

    // What the game's character material takes besides its images. These are the material's own values, which an
    // instance replaces one by one.
    struct Shading {
        // Whether the material is that one, mat_pc_master. Champions with a material of their own are lit from their
        // diffuse image alone, which is all those materials share with it.
        bool character = false;
        // mat_pc_master_v2, which lights its diffuse image by the light all round alone: its main light adds only highlights.
        bool secondMaster = false;
        std::array<float, 3> emissive{}; // Times its glow. None unless an instance names one: the material's own is a stand-in.
        std::array<float, 3> transmission{0.12f, 0.03f, 0.025f};
        std::array<float, 4> rim{3, 3.5f, 4, 3}; // A colour and the power of its falloff.
        float specularPower = 3, specularPowerHigh = 40;
        bool operator==(const Shading&) const = default;
    };

    struct Section {
        int image = -1; // -1 draws in plain grey.
        int slot = -1;  // Of the mesh's materials.
        std::uint32_t firstIndex = 0, indexCount = 0;
        // More of Body::images, each -1 when the material has none: its normals, its specular colour with which of the
        // two powers to use in the alpha, and its masks for metal, glow, rim and skin in that order.
        int normal = -1, specular = -1, masks = -1;
        Shading shading;
        bool seeThrough = false; // In a see-through material, which only the game's look of it shows.
        bool onDemand = false;   // As ShownOnDemand: drawn only while the picture asks for it.
    };

    // A joint's matrix in the order the vertex shader reads it.
    struct alignas(16) JointRows {
        float rows[3][4];
    };

    void KeptAsBytes(JointRows*);

    // Case doesn't matter in clip and joint names.
    struct NameOrder {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const;
    };

    using NameIndex = std::map<std::string, int, NameOrder>;

    // A joint comes after its parent and right before everything below it.
    struct JointTree {
        std::vector<int> parents; // -1 for a root.
        std::vector<int> ends;    // One past the last joint below each joint.
        NameIndex joints;
        // -1 when there is none, as for a joint nothing visible hangs from.
        int FindJoint(std::string_view name) const;
    };

    // A champion's body or what they hold, with only the joints this level of detail moves with
    // and what they hang from.
    struct Body : JointTree {
        std::vector<Vertex> vertices;
        std::vector<std::uint32_t> indices;
        // The solid sections come first, then the see-through ones, up to steadyIndices, then the on-demand ones.
        std::uint32_t solidIndices = 0, steadyIndices = 0;
        std::vector<Section> sections;
        std::vector<Image> images;
        std::vector<JointRows> inverseBind;
        // The game's own shading for each section, in the same order. Null when none was asked for.
        std::shared_ptr<const ChampionLook::Look> look;
    };

    // Blob can't take apart a struct with a base, so every field is named here, the tree's first.
    template<typename Archive, typename Self>
        requires std::same_as<std::remove_const_t<Self>, Body>
    void BlobFields(Archive& archive, Self& body) {
        archive(body.parents, body.ends, body.joints, body.vertices, body.indices, body.solidIndices, body.steadyIndices, body.sections, body.images, body.inverseBind, body.look);
    }

    // Rotations and translations as 16-bit fixed point, since a float's reach is wasted on them.
    using PackedValue = std::array<std::int16_t, 4>;
    // One joint through one clip. A track that doesn't move holds one value, shared with any other
    // that holds the same.
    struct Track {
        std::uint32_t rotationAt : 31, rotationMoves : 1;
        std::uint32_t translationAt : 31, translationMoves : 1;
    };

    void KeptAsBytes(Track*);

    struct Clip {
        std::string name;
        float seconds = 0;
        int frames = 1;
        std::size_t firstTrack = 0;
    };

    // Which of two weapons in one mesh a joint belongs to, as Strix's rifle and pistol.
    enum class WeaponForm : std::uint8_t {
        Any,
        Main,
        Swapped
    };

    // One matrix of a palette: the clips' world matrix of a joint times a mesh's inverse bind.
    struct PaletteEntry {
        int joint = -1; // -1 stays where the mesh has it.
        // Where this collapses to while the other form is in use.
        int collapsesTo = -1;
        WeaponForm form = WeaponForm::Any;
        JointRows inverseBind{};
        // A weapon's joint in Clips::weaponOwn, which places it instead, from the joint it hangs from in both: anchorHere in these
        // clips and anchorOwn in those. -1 for none.
        int own = -1, anchorHere = -1, anchorOwn = -1;
    };

    // Every clip of a set, for the body they were exported against and the weapon baked with
    // them, and no other. The joints are all that those two hang from.
    struct Clips : JointTree {
        std::vector<Clip> all;
        NameIndex names;
        std::vector<Track> tracks; // Per clip, one for each joint.
        std::vector<PackedValue> values;
        float metresPerStep = 0;
        std::vector<PaletteEntry> palette; // One for each joint of the body, then of the weapon.
        std::size_t bodyEntries = 0;
        std::vector<int> weaponPlacers; // The joints that place a weapon, from which a clip can throw it.
        // First-person clips throw a weapon by moving the joints it hangs from, whatever places them.
        bool firstPerson = false;
        std::vector<int> hands; // Both hands or neither, to measure such a weapon's distance from.
        // The set exported against the weapon's own mesh, as the game plays it on the weapon, for its joints that rest elsewhere
        // than the body's of the same names: Sha Lin's arrow sits on his bow's string by these and 21 cm off it by the body's.
        // Posed with the same clips by name. Null for none.
        std::shared_ptr<const Clips> weaponOwn;
        std::vector<int> weaponOwnClip; // By clip here: the one of the same name in weaponOwn, or -1.
        // -1 when there is none.
        int Find(std::string_view name) const;
    };

    // As Body's.
    template<typename Archive, typename Self>
        requires std::same_as<std::remove_const_t<Self>, Clips>
    void BlobFields(Archive& archive, Self& clips) {
        archive(clips.parents, clips.ends, clips.joints, clips.all, clips.names, clips.tracks, clips.values, clips.metresPerStep, clips.palette, clips.bodyEntries, clips.weaponPlacers, clips.firstPerson, clips.hands, clips.weaponOwn, clips.weaponOwnClip);
    }

    // The ways a body goes, by which an anim tree picks what plays on each part of it. A run is one of eight, clockwise from
    // straight ahead, and a body in the air keeps the way it would go on the ground.
    namespace BodyWay {
        constexpr std::size_t Directions = 8;
        constexpr std::size_t Standing = 0;
        constexpr std::size_t Turning = 1; // Standing, while the legs step round under it.
        constexpr std::size_t Running = 2;
        constexpr std::size_t InAir = Running + Directions;
        constexpr std::size_t InAirRunning = InAir + 1;
        constexpr std::size_t Count = InAirRunning + Directions;
    } // namespace BodyWay

    // The parts of a body its plays show on, as the per-bone blends of its tree cut it.
    struct BodyParts {
        // For each way the body goes, which of the shares counts: -1 for no part of the body.
        using Part = std::array<int, BodyWay::Count>;
        std::vector<Part> parts;
        std::vector<std::vector<float>> shares; // Each with one for every joint of the clips.
        // The joints where a part begins that keeps the turn its own clip gives it in the model's space, in their order.
        std::vector<int> keepTurn;
    };

    // One clip's part in a pose. Layers apply in order, each over the result of those before it.
    struct PoseLayer {
        int clip = -1;  // From Clips::Find.
        float time = 0; // Seconds into the clip, held at its ends. Looping is the caller's.
        // How much of this layer shows. For two neighbouring directions, the first at 1 and the
        // second at its share.
        float weight = 1;
        // From Clips::FindJoint: only this joint and those below it, as an upper body from the spine. -1 for all.
        int startJoint = -1;
        // A clip whose first frame is the pose to measure from: this layer then adds its difference
        // from that pose instead of replacing, as aim offsets do from their centre clip.
        int additiveTo = -1;
        // Into BodyParts::parts: shows there instead of from startJoint down. -1 for none.
        int part = -1;
        // Shares its place with the layer before it instead of going over it, each by its weight there. Of layers with a part.
        bool beside = false;
        bool operator==(const PoseLayer&) const = default;
    };

    // One bone of the game's aim offset (AnimNodeAimOffset): the turn it takes in the model's space on top of what the bones
    // above it took, and how far it moves, with the aim straight ahead, full up and full down. Turns are x, y, z, w.
    struct AimBone {
        int joint = -1;
        std::array<float, 4> centre{0, 0, 0, 1}, up{0, 0, 0, 1}, down{0, 0, 0, 1};
        std::array<float, 3> centreMove{}, upMove{}, downMove{}; // Metres.
        bool operator==(const AimBone&) const = default;
    };

    // An aim node's profile: its bones in the clips' joint order.
    struct AimProfile {
        std::vector<AimBone> bones;
    };

    struct PoseAim {
        std::shared_ptr<const AimProfile> profile; // Null for none.
        float pitch = 0;                           // From -1 full down to 1 full up.
        bool operator==(const PoseAim&) const = default;
    };

    struct Pose {
        // A first-person pose holds most as a toggle switches in the air: two stances' runs and jumps beside the rest.
        static constexpr int MaxLayers = 20;
        std::array<PoseLayer, MaxLayers> layers{};
        int count = 0;
        // What the layers' parts are of, null for a pose without any, and how much the body goes each way, adding up to 1.
        std::shared_ptr<const BodyParts> bodyParts;
        std::array<float, BodyWay::Count> going{};
        // Aim offsets over the layers' result, in order: those of the clips that show.
        std::array<PoseAim, 3> aims;
        bool swappedWeapon = false; // The second of two weapons in one mesh.
        // A weapon that falls from dead hands is still there, unlike one thrown at someone.
        bool dying = false;
        // Joints drawn at another size with all that hangs from them, as the game's skeletal controls scale a thrown blade to
        // nothing and a head down under a helmet.
        struct JointSize {
            int joint = -1;
            float size = 1;
            bool operator==(const JointSize&) const = default;
        };

        static constexpr int MaxSizes = 16;
        std::array<JointSize, MaxSizes> sizes{};
        int sizeCount = 0;
        // Joints turned in their own frames on top of everything above, as skeletal controls of the game's trees roll the
        // wheel of Yagorath's travel form and spin Ruckus's barrels.
        struct JointTurn {
            int joint = -1;
            std::array<float, 4> turn{0, 0, 0, 1}; // x, y, z, w.
            bool operator==(const JointTurn&) const = default;
        };

        static constexpr int MaxTurns = 12;
        std::array<JointTurn, MaxTurns> turns{};
        int turnCount = 0;
        // Joints moved along the axes of a frame's joint on top of everything above, as Grohk's crystal floats up and down.
        struct JointMove {
            int joint = -1, frame = -1;
            std::array<float, 3> move{}; // Metres.
            bool operator==(const JointMove&) const = default;
        };

        static constexpr int MaxMoves = 14; // Torvald's own hands need most of these and of the turns below.
        std::array<JointMove, MaxMoves> moves{};
        int moveCount = 0;
        // Joints turned and moved in the model's space with all that hangs from them, on top of everything above: the upper
        // body turned back to where the player looks while the legs stand turned in place, a player's own arms thrown about
        // by a hit, and Torvald's pipes, which rattle.
        struct ModelSpaceTurn {
            int joint = -1;
            std::array<float, 4> turn{0, 0, 0, 1}; // x, y, z, w.
            std::array<float, 3> move{};           // Metres.
            bool operator==(const ModelSpaceTurn&) const = default;
        };

        static constexpr int MaxModelSpaceTurns = 16;
        std::array<ModelSpaceTurn, MaxModelSpaceTurns> modelSpaceTurns{};
        int modelSpaceTurnCount = 0;
        // What the body blends from into all of the above, null for nothing.
        std::shared_ptr<const struct PoseLeft> left;
        void Add(const PoseLayer& layer) {
            if (count < MaxLayers) {
                layers[count++] = layer;
                return;
            }
            // A full pose gives up its faintest layer, which shows least, for a stronger one.
            const auto faintest = std::min_element(layers.begin(), layers.end(), [](const PoseLayer& a, const PoseLayer& b) { return a.weight < b.weight; });
            if (faintest->weight >= layer.weight) return;
            const bool led = !faintest->beside;
            std::move(faintest + 1, layers.end(), faintest);
            layers.back() = layer;
            if (led) faintest->beside = false;
        }

        void Resize(int joint, float size) {
            if (sizeCount < MaxSizes) sizes[sizeCount++] = {joint, size};
        }

        void Turn(int joint, const std::array<float, 4>& turn) {
            if (turnCount < MaxTurns) turns[turnCount++] = {joint, turn};
        }

        void Move(const JointMove& move) {
            if (moveCount < MaxMoves) moves[moveCount++] = move;
        }

        void TurnInModel(const ModelSpaceTurn& turn) {
            if (modelSpaceTurnCount < MaxModelSpaceTurns) modelSpaceTurns[modelSpaceTurnCount++] = turn;
        }

        bool operator==(const Pose&) const = default;
    };

    // A pose of another clip set of the same body that a pose takes over from, as of someone who mounts.
    struct PoseLeft {
        std::shared_ptr<const Clips> clips;
        std::shared_ptr<const std::vector<int>> joints; // By joint of the clips that take over: the one in these clips, or -1.
        Pose pose;                                      // Without one of its own.
        float share = 0;                                // How far the other has taken over.
    };

    enum class MeshKind {
        Body,
        Weapon
    };

    // A material's values by the name the file gives it, which is its path in the game's package.
    using ShadingOf = std::function<Shading(const std::string& material)>;
    // The game's shading for every section, given each one's material by that name.
    using LookOf = std::function<std::shared_ptr<ChampionLook::Look>(std::span<const std::string> sectionMaterials)>;
    // Material slots whose sections the game draws only now and then, invisible otherwise: Androxus's revolver's dragon, which
    // Accursed Arm forms either in slot 2, set to its effect's material, or in a skin's own dragon slot (TgDeviceForm_AccursedArm).
    struct ShownOnDemand {
        std::map<int, std::string> drawnIn; // By material slot: the material its sections are drawn in then.
    };

    // Throw when the file can't be used. Without shadingOf every material is lit from its diffuse image alone.
    std::shared_ptr<const Body> BakeMesh(std::vector<std::uint8_t> file, MeshKind kind, const ShadingOf& shadingOf = {}, const LookOf& lookOf = {}, const std::optional<ShownOnDemand>& onDemand = std::nullopt);
    enum class Viewpoint {
        ThirdPerson,
        FirstPerson
    };

    // The weapon may be null. Anything it hangs from that the body doesn't is kept for it. A joint
    // either mesh has and the clips don't goes with what it hangs from. keepJoints are kept too while the
    // set has room, though nothing hangs from them, as the seat a rider sits on and the joints of a weapon's sockets.
    // With weaponFile, the same set exported against the weapon's mesh, the weapon is posed by that (Clips::weaponOwn).
    std::shared_ptr<const Clips> BakeClips(std::vector<std::uint8_t> file, const Body& body, const Body* weapon, Viewpoint viewpoint = Viewpoint::ThirdPerson, std::span<const std::string> keepJoints = {}, std::vector<std::uint8_t> weaponFile = {});
    // No clips, which hold the body at rest: for a mesh the game never animates, as the payload's.
    std::shared_ptr<const Clips> RestClips(const Body& body);

    // For each joint of some clips the one of the same name in others of the same body, or -1.
    std::vector<int> SameJoints(const Clips& clips, const Clips& others);
    // Fills the palette with one entry for each of Clips::palette. The first layer always counts in
    // full over the whole body, and layers naming a clip that doesn't exist are skipped. No usable
    // layer leaves the rest pose. A weapon's part that isn't to show collapses to nothing.
    void PosePalette(const Clips& clips, const Pose& pose, JointRows* palette);
    // How much of a joint a layer with a part takes from the layers before it, or of the body where it shows at all without
    // a joint. The weight of any other layer.
    float ShareAt(const Pose& pose, int layer, int joint = -1);
    // Where a joint of the clips stands in the model's own space for a pose, in metres. The origin with no usable layer.
    std::array<float, 3> JointPosition(const Clips& clips, const Pose& pose, int joint);
    // The same joint's turn and place together, its own axes as the columns. None with no usable layer.
    std::optional<JointRows> JointMatrix(const Clips& clips, const Pose& pose, int joint);
    // Whether the pose draws a joint, or one it hangs from, at no size.
    bool Hidden(const Clips& clips, const Pose& pose, int joint);
} // namespace MatchLedger::ChampionModel
