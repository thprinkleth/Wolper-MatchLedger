#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerGameShaders.h"
#include "Assets/MatchLedgerMaterialCurves.h"
#include "Assets/MatchLedgerPackageObjects.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerImage.h"

// A champion's materials drawn with the game's own compiled pixel shaders, as its skinned meshes are lit in a match:
// one light and its harmonics (the engine's SH light policy), or with the game's SHSecondaryLighting off one light and a
// sky light (its directional light policy with a sky light). Read from the player's install on a loading thread and
// held in memory only. A material whose shader, constants or images can't all be accounted for gets none, and the
// view draws it with its own port of the character material instead.
//
// To draw a section: bind the vertex shader with ChampionModel's vertex and instance elements (the view's skinned
// layout with TANGENT), the pixel shader, constant buffer 0 as the material's constants with the light written at its
// registers and the timed ones worked out for the moment, and constant buffer 2 as the engine's pixel offsets
// (register 3 the diffuse override, (0, 0, 0, 1), and register 9 the time in seconds). The vertex shader reads the
// view's Scene block at b0 (worldToClip, then the eye in the map's axes) and its ModelLight block at b1 (the light's
// direction in the map's axes first), and the palette rows at t1. The pixel shader writes linear light, which still
// wants the map's finishing.
namespace MatchLedger::ChampionLook {
    struct TextureSlot {
        std::uint8_t slot = 0, sampler = 0;
        int texture = -1;      // In Look::textures, or Look::cubes for a cube.
        std::string parameter; // The material's name for it, lowercase. Empty for one it doesn't name.
    };

    // The engine's EBlendMode, in its order.
    enum class Blend : std::uint8_t {
        Opaque,
        Masked,
        Translucent,
        Additive,
        Modulate,
        ModulateAndAdd
    };

    struct Material {
        std::string name;                        // The last of its path, lowercase.
        int pixelShader = -1, vertexShader = -1; // In Look::pixelShaders and Look::vertexShaders. -1: none.
        Blend blend = Blend::Opaque;
        // BLEND_SoftMasked: solid too, but the game outlines nothing in it.
        bool softMasked = false;
        std::vector<std::array<float, 4>> constants; // Constant buffer 0 as the material leaves it, with no light, at time zero.
        // Where a draw writes its light: the colour in one register and the seven harmonics as MapLight packs them, or with
        // skyLight the sky light's upper and lower colours (MapLight::SkyLightOf) instead of the harmonics.
        std::uint32_t lightColorRegister = 0, harmonicsRegister = 0;
        bool skyLight = false;
        std::uint32_t upperSkyRegister = 0, lowerSkyRegister = 0;
        bool lit = true; // An unlit overlay's shader takes no light, and has no such registers.
        // A see-through material that reads the frame's depth for its soft edges, in texture slot 1, which the draw fills.
        bool readsFrameDepth = false;
        // One that reads the picture behind it there instead, in linear light, which the draw copies before it.
        bool readsSceneColor = false;
        // One whose shader mixes that picture in by its opacity, so that nothing is left to blend, as Ying's mirror does.
        bool mixesItself = false;
        bool twoSided = false;
        bool depthFirst = false; // Its depth goes down before it, so that only its nearest faces show.
        // The constants that move with the time, as a glow's pulse does, for a draw to work out again over the others.
        std::vector<GameShaders::PlacedRoot> timed;
        std::vector<TextureSlot> textures, cubes;
        std::uint32_t samplers = 0; // Bits by slot, as the shader declares them.
        // The parameters its constants read, at most 32, as the material names them, and each constant that reads any:
        // a draw that sets one, as the game's scripts set some as they go, works out those again.
        struct Driven {
            std::uint32_t reg = 0;
            int component = -1;      // Of a register of scalars, or -1 for the whole of a vector's.
            int root = -1;           // In table.
            std::uint32_t reads = 0; // Bits by parameter.
        };

        std::vector<std::string> parameters;
        std::vector<Driven> driven;
        std::shared_ptr<const GameShaders::UniformTable> table;     // Null when nothing is driven or timed.
        std::shared_ptr<const GameShaders::ParameterValues> values; // Its own, under what a draw sets.
        // What a time-varying instance changes from the moment it is laid on, for a draw to set at its age.
        std::vector<MaterialCurves::Parameter> aging;
        std::vector<PackageObjects::MaterialState> states; // Its chain's, the nearest of each name.
    };

    struct Look;

    // The one material some sections wear in place of their own for a while.
    struct Replacement {
        std::shared_ptr<const Look> look;
        std::vector<std::string> takesOver; // The images of their own it takes over, by their parameters.
        bool operator==(const Replacement&) const = default;
    };

    // A parameter as a draw sets it, by the game's name, which case doesn't matter in. A scalar's value is in all four.
    struct Setting {
        static constexpr std::uint32_t Everywhere = ~0u;
        std::string_view name;
        std::array<float, 4> value{};
        std::uint32_t sections = Everywhere;        // Of the mesh, bits by their place in it.
        std::shared_ptr<const Replacement> instead; // What those sections wear meanwhile, null for their own.
        bool operator==(const Setting&) const = default;
    };

    // A name that stays for a Setting to view, whatever read it goes.
    std::string_view SettingName(std::string_view name);

    // What a player's meshes are drawn with: the body's (the arms' in first person) and the held weapon's.
    struct MeshSettings {
        std::vector<Setting> body, weapon;
        bool operator==(const MeshSettings&) const = default;
    };

    // Writes over constants, as the material leaves them, the registers that read the time, in seconds, or any of these
    // settings of its section, worked out with both. A later setting of a parameter goes over an earlier one.
    void Apply(const Material& material, std::size_t section, std::span<const Setting> settings, float time, std::span<std::array<float, 4>> constants);

    struct Look {
        std::vector<Material> materials; // One for each material asked about, in that order.
        std::vector<std::vector<std::uint8_t>> pixelShaders, vertexShaders;
        std::vector<StoredImage> textures;
        // Shared between looks where they come from the same object, as the character material's default reflection does.
        std::vector<std::shared_ptr<const std::array<StoredImage, 6>>> cubes;
    };

    // Adds what each section's material holds under a state's name, over what is there.
    void AddState(const Look& look, std::string_view name, std::vector<Setting>& settings);

    // The images these materials take from the packages the game always has loaded (the character material's default
    // reflection is TgGame's). Each is asked of Tempest's tool once a session; Read finds them after this. On the tool's
    // thread.
    void Fetch(const GameFiles::Call& call, const std::filesystem::path& package, std::span<const std::string> materials, int materialQuality);
    // The materials by the object paths a mesh's file names them with, their images as sizing gives and their shaders at
    // the material quality (PackageObjects::ReadMaterial's), which Fetch must have been given too, lit by a sky light where
    // skyLight and the material has that shader.
    // Never null: a package that can't be read gives every material a reason instead. Needs COM on the calling thread.
    // loadedEarlier is a package the game has loaded before this one, as a match's is before its lobby model's: an image it
    // holds under the same path is the one the game goes on showing, and the one read.
    std::shared_ptr<Look> Read(const std::filesystem::path& package, std::span<const std::string> materials, const Quality::TextureSizing& sizing, int materialQuality, bool skyLight, const std::filesystem::path& loadedEarlier = {});
    // A material's parameter values through its whole parent chain, nearest first, whether or not it has shaders. Empty for
    // one the package doesn't hold.
    GameShaders::ParameterValues ValuesOf(const std::filesystem::path& package, const std::string& material);
} // namespace MatchLedger::ChampionLook
