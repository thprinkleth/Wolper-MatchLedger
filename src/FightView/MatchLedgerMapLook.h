#pragma once

#include <array>
#include <concepts>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerGameShaders.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerImage.h"

struct D3D11_INPUT_ELEMENT_DESC;

// Everything needed to draw a map with the game's own compiled pixel shaders, read
// from the player's install and held in memory only. MapScene remains the plain
// look: nothing here runs unless Request is called.
//
// Request queues the load on GameFiles' second thread; its few calls to the tool go
// ahead of the tool's waiting jobs. Read answers on any thread; nothing
// here touches the GPU, so the caller creates its objects at its own pace from plain
// arrays. A Scene stays valid for as long as its shared_ptr is held; Release forgets
// the service's own copy and abandons a running load at its next stage. Call it once
// the GPU has everything, and again when the map goes, as with MapScene.
//
// To draw: bind vertices and indices (R32_UINT) once, and the GlobalConstants as pixel
// constant buffer 2. For each Draw bind its Material's shaders, textures and blend, its
// ConstantBlock as pixel constant buffer 0, then DrawIndexed(indexCount, firstIndex,
// baseVertex). Draws are sorted: opaque first, and by shader within a blend. The game's
// pixel shaders write linear light, so the target should encode sRGB. MapLookGpu does this.
namespace MatchLedger::MapLook {
    enum class Light : std::uint8_t {
        None,
        Vertex,
        Texture,
        Place // Nothing is baked into it, so the game works its light out where it stands, as for gates and what else moves.
    };

    enum class Blend : std::uint8_t {
        Opaque,
        Masked, // The pixel shader discards; draw as opaque.
        Translucent,
        Additive,
        Modulate
    };

    // World space, baked per placement, so draws need no transform. Placements share
    // index ranges through baseVertex. Axes and units are the game's: the vertex
    // shaders convert to the view's axes themselves.
    struct Vertex {
        float position[3];
        std::int8_t tangent[4];
        std::int8_t normal[4];  // w's sign gives the binormal.
        std::uint8_t color[4];  // Painted, or white.
        std::uint16_t uv[4][2]; // Half floats.
        // Light::Texture: the light map's two floats. Light::Vertex: two encoded colours, which the vertex shaders decode.
        std::uint8_t light[8];
    };

    static_assert(sizeof(Vertex) == 48);
    void KeptAsBytes(Vertex*);

    // The elements a vertex shader of this kind reads, in D3D11 form, valid forever.
    std::pair<const D3D11_INPUT_ELEMENT_DESC*, unsigned> InputElements(Light light);

    // Compiled here, with the camera in constant buffer 0:
    //     row_major float4x4 worldToClip; // FightView's, in the view's axes and metres.
    //     float4 eyeInGameUnits;          // (x, z, y) * 100 of the view's eye.
    //     float4 fogParameters;           // Density at the eye, falloff, light exponent, start distance.
    //     float4 oppositeColor;           // With the least share of the scene in w.
    //     float4 lightColor;
    //     float4 lightDirection;
    // Light::Place also takes what MapLight says of the place in constant buffer 2:
    //     float4 placeToLight, placeColor, placeHarmonics[7];
    // The axis swap mirrors the world, so a game's front face comes out counter-clockwise.
    struct VertexShader {
        Light light = Light::None;
        std::vector<std::uint8_t> code;
    };

    struct TextureSlot {
        std::uint8_t slot = 0, sampler = 0;
        int texture = -1; // In Scene::textures, or Scene::cubes for a cube. -1: bind mid grey, or a black cube.
    };

    struct Cube {
        std::array<StoredImage, 6> faces; // All of one size and format.
    };

    struct Material {
        std::string name;
        int pixelShader = -1; // In Scene::pixelShaders. -1: draw with fallbackTexture and a plain shader.
        int vertexShader = -1;
        Light light = Light::None;
        Blend blend = Blend::Opaque;
        bool twoSided = false;
        bool readsFrameDepth = false; // Texture slot 1 is the frame's depth, resolved, in a sampler no texture claims.
        std::vector<TextureSlot> textures, cubes;
        std::uint32_t samplerSlots = 0;
        int lightMapSlot = -1, lightMapSampler = -1; // Two in a row when the draw has two pages.
        int ambientRegister = -1;                    // In the draw's constants, where the shader adds diffuse times this colour. Left at zero.
        int fallbackTexture = -1;                    // -1: plain grey.
    };

    struct Draw {
        std::uint32_t firstIndex = 0, indexCount = 0;
        std::int32_t baseVertex = 0;
        int material = 0;
        std::array<int, 2> lightMap{-1, -1}; // Textures for lightMapSlot and the one after it.
        int constants = -1;                  // In Scene::constantBlocks. -1 for a fallback.
        bool flipped = false;                // The placement mirrors its mesh, so its front face changes side.
        bool takesDecals = false;            // Never set with Limits::decals off.
        bool stopsLight = false;             // Shades what a light environment lights.
        // A sphere around the placement, in game units.
        std::array<float, 3> center{};
        float radius = 0;
        int mover = -1; // In Scene::movers, for a mesh of an actor the map's script can move or hide.
    };

    // Constant buffer 0 of a pixel shader, and the only per-draw data the shaders read.
    struct ConstantBlock {
        std::uint32_t firstRegister = 0, registers = 0; // In Scene::constants. No registers: the shader reads none.
    };

    // Constant buffer 2 of every pixel shader. Register 0 is the screen's scale and bias and 1 turns
    // depth into distance, both for reading the frame's depth; 3 and 4 are colour overrides, off; 9 is the
    // time in seconds, which most moving water, sky and glow shaders read directly.
    inline constexpr std::size_t GlobalRegisters = 10;
    using GlobalConstants = std::array<std::array<float, 4>, GlobalRegisters>;

    // The light round what is bright, in linear light.
    struct Bloom {
        std::array<float, 3> light{0.4f, 0.4f, 0.4f}; // Times what the picture gives. Black: the map has none.
        float threshold = 1;                          // Light up to here gives none.
        float blendThreshold = 10;                    // The less, the darker the picture has to be for all of it to show.
        float kernel = 16;                            // How wide it spreads, in the picture's pixels at 1280 across.
    };

    // What the game does to a map's finished picture, from the map's world settings. It runs all but the bloom
    // through a 256 by 16 table in gamma space.
    struct Tone {
        std::array<float, 3> highlights{1, 1, 1}, midtones{1, 1, 1}, shadows{}, colorize{1, 1, 1};
        float desaturation = 0;
        int lookupTable = -1; // In Scene::textures. -1: only the settings above.
        Bloom bloom;
    };

    // The map's exponential height fog. Colours are in linear light and lengths in game units.
    struct Fog {
        bool present = false;
        float height = 0, density = 0, falloff = 0, startDistance = 0;
        float lightExponent = 1; // How the colour turns from the light's to the opposite one, away from the light.
        float leastScene = 0;    // The share of the scene the thickest fog still lets through.
        std::array<float, 3> oppositeColor{}, lightColor{}, lightDirection{0, 0, 1};
    };

    // Bytecode for what surrounds the game's shaders, compiled once away from the presentation thread.
    struct EffectShaders {
        std::vector<std::uint8_t> screenVs, fogPs, fogMsPs, depthPs, depthMsPs, lookupPs, plainVs, plainPs;
    };

    // A constant block that changes as the map is drawn: one whose material moves with the time, as panning water,
    // waterfalls and pulsing glows do, or one of a mesh the game recolours, as its capture point is taken (a
    // TgStaticMeshActor_CapturePoint the point lists) or for the team that sees it (a TgStaticMeshActor_TeamColor), or one
    // whose material reads where the camera is, as a barrier that shows from near by. LiveConstants fills it for a moment.
    struct LiveBlock {
        int block = -1; // In Scene::constantBlocks.
        std::shared_ptr<const GameShaders::UniformTable> table;
        std::shared_ptr<const GameShaders::ParameterValues> values;
        std::vector<std::array<float, 4>> constants; // The block as baked, at time zero.
        std::vector<GameShaders::PlacedRoot> roots;  // Only those that change.
        bool moves = false;                          // With the time.
        std::optional<std::array<float, 3>> point;   // The capture point that recolours it.
        int team = 0;                                // A team-coloured mesh's own (nTaskForce), else 0.
        int cameraRegister = -1;                     // Where it takes the camera's place, or -1.
    };

    // What a live block shows at a moment.
    struct LiveState {
        float seconds = 0; // On the replay's clock.
        // Its capture point's state as TgStaticMeshActor_CapturePoint.SetCaptureStatus takes it: 0 for nobody's, 1 the
        // viewer's team's, 2 the other team's, and how far it is taken, 0 to 1.
        int status = 0;
        float percent = 0;
        int viewersTeam = 0; // 0 leaves a team-coloured mesh as the map has it.
        std::array<float, 3> eye{};
        bool operator==(const LiveState&) const = default;
    };

    // Into constants, which takes the block's registers. Scratch is any values, kept from call to call so that a redraw's
    // many blocks allocate nothing.
    void LiveConstants(const LiveBlock& live, const LiveState& state, GameShaders::ParameterValues& scratch, std::vector<std::array<float, 4>>& constants);

    // When an emitter runs: always, or as a spawn gate switches it (TgSpawnGate.Activate and Deactivate), its curtain
    // while the gate is shut and its team's mark while it is open.
    enum class Runs : std::uint8_t {
        Always,
        GateShut,
        GateOpen
    };

    // A particle system the map places with an emitter actor, which the game starts as the level loads or a spawn gate
    // switches. Those that wait for other gameplay to start them, as a payload's explosion does, are left out.
    struct Emitter {
        std::string system; // The system's object path, as Effects names systems.
        std::array<float, 3> at{};
        std::array<float, 3> forward{1, 0, 0};
        std::array<float, 3> up{0, 0, 1};
        float scale = 1;                       // The mean of its three axes'.
        std::array<float, 3> stretch{1, 1, 1}; // Each axis' own share of it.
        int taskForce = 0;                     // A team-coloured emitter's team (TgEmitter_TeamColor.nTaskForce), else 0.
        Runs runs = Runs::Always;
        std::uint8_t gate = 0; // Its gate's TgSpawnGate.ESpawnGateType.
    };

    // An InterpActor, which the map's Kismet can move or hide (MapScript): its draws are baked where its level puts it.
    struct Mover {
        std::string level; // The level package's name, lower case.
        std::size_t exportIndex = 0;
    };

    // A spawn gate, or an invisible wall the map's script takes away and puts back (MapScript::Wall). Its triangles are as
    // Scene::cameraStops.
    struct SwitchedWall {
        std::string level; // As a mover's.
        std::size_t exportIndex = 0;
        // A spawn gate's TgSpawnGate.ESpawnGateType, or -1, and the side the map gives it to.
        int gate = -1;
        int team = 0;
        std::vector<std::array<float, 9>> triangles;
    };

    struct Scene {
        std::vector<Vertex> vertices;
        std::vector<std::uint32_t> indices;
        std::vector<Draw> draws;
        std::vector<Mover> movers;
        std::vector<Material> materials;
        std::vector<VertexShader> vertexShaders;
        std::vector<std::vector<std::uint8_t>> pixelShaders;
        std::vector<StoredImage> textures;
        std::vector<Cube> cubes;
        std::vector<ConstantBlock> constantBlocks;
        std::vector<std::array<float, 4>> constants;
        std::vector<LiveBlock> liveBlocks;
        std::vector<Emitter> emitters;
        // What the game's camera behind a player can't pass, which isn't what is drawn: the level's blocking volumes and the
        // simple shapes its meshes collide as. Triangles as three corners each, in game units.
        std::vector<std::array<float, 9>> cameraStops;
        std::vector<SwitchedWall> switchedWalls; // Those it can't pass only while they stand.
        Tone tone;
        Fog fog;
        const EffectShaders* effects = nullptr; // Never destroyed.
    };

    // What Blob keeps of one: all but `effects`, which are this run's own, and `textures`, half of its bytes, which the
    // loader keeps one by one so that they are read back side by side with the rest.
    template<typename Archive, typename Self>
        requires std::same_as<std::remove_const_t<Self>, Scene>
    void BlobFields(Archive& archive, Self& scene) {
        archive(scene.vertices, scene.indices, scene.draws, scene.movers, scene.materials, scene.vertexShaders, scene.pixelShaders, scene.cubes, scene.constantBlocks, scene.constants, scene.liveBlocks, scene.emitters, scene.cameraStops, scene.switchedWalls, scene.tone, scene.fog);
    }

    // Result::progress counts 0 while the job waits, then each load stage in turn, up to this at the end.
    inline constexpr int StageCount = 11;
    struct Result {
        std::shared_ptr<const Scene> scene;                      // Null while loading or after a failure.
        std::string error;                                       // A failure leaves the plain look as the only one.
        std::shared_ptr<const GameFiles::LoadProgress> progress; // Of the load wanted now.
    };

    struct Limits {
        Quality::TextureSizing layerTextures{512};
        Quality::TextureSizing lightMaps{4096};
        Quality::TextureSizing cubeFaces{256};
        // As the engine's DetailMode: a placed mesh or emitter set to a higher one isn't drawn.
        int detailMode = 2;
        bool detailLevels = true; // Quality::Settings' own.
        bool fog = true;
        int materialQuality = 0; // PackageObjects::ReadMaterial's.
        bool decals = true;      // Whether Decals needs to know what they lie on.

        bool operator==(const Limits&) const = default;
    };

    // Starts loading unless this map is already wanted at these limits. Safe on any thread.
    void Request(const std::string& map, Limits limits = {});
    Result Read();
    void Release();
} // namespace MatchLedger::MapLook
