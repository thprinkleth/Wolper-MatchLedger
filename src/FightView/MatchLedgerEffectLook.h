#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameFiles.h"
#include "Assets/MatchLedgerGameShaders.h"
#include "Assets/MatchLedgerMaterialCurves.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerImage.h"

struct D3D11_INPUT_ELEMENT_DESC;

// The game's own compiled pixel shaders for its particle effects, as MapLook has them for maps: for each material an
// effect uses, the shader of the vertex factory an emitter draws with, the constants and textures it binds, and a vertex
// shader made here that feeds it what the game's would. Read from the player's own package files; nothing here touches
// the GPU. A material whose shader can't be found has none, and the effect draws it the old way.
namespace MatchLedger::EffectLook {
    // How an emitter's particles reach the GPU, which picks one of its material's shaders.
    enum class Factory : std::uint8_t {
        Sprite,
        SubUv,
        SpriteDynamic,
        SubUvDynamic,
        Trail,
        TrailDynamic,
        Mesh,
        Decal // Laid on the map's surfaces.
    };

    inline constexpr std::size_t FactoryCount = 8;
    constexpr std::uint8_t Bit(Factory factory) {
        return static_cast<std::uint8_t>(1u << static_cast<unsigned>(factory));
    }

    enum class Blend : std::uint8_t {
        Opaque,
        Masked,
        Translucent,
        Additive,
        Modulate
    };

    // What every particle factory's vertex shader here reads, in engine units and the game's axes.
    struct ParticleVertex {
        float position[3];
        // The frame's corner, and the next frame's for a blended sub-image. A decal's place in its picture, how squarely it
        // meets the surface here (0 to 1), and how far into the surface from its middle this is.
        float uv[4];
        float color[4];
        float dynamic[4];
        float right[3], up[3]; // The quad's own axes, for the material's tangent space.
        float frameBlend;
    };

    static_assert(sizeof(ParticleVertex) == 88);
    // A mesh particle: the mesh's own vertices (MapScene::Vertex) and these rows per particle, in engine units.
    struct MeshInstance {
        float rows[3][4];
    };

    std::pair<const D3D11_INPUT_ELEMENT_DESC*, unsigned> InputElements(bool mesh);

    // Vertex shaders here read in constant buffer 0:
    //     row_major float4x4 worldToClip; // The fight view's, in the view's axes and metres.
    //     float4 eye;                     // In engine units.
    struct TextureSlot {
        std::uint8_t slot = 0, sampler = 0;
        int texture = -1; // In Look::textures; -1 binds mid grey.
    };

    // A constant that changes between draws: with the game's clock, with a mesh particle's own colour or values, or as a
    // decal fades.
    struct Moving {
        std::uint16_t reg = 0;
        std::int8_t lane = -1; // -1 for a whole vector, else the scalar's place in its register.
        int root = 0;
    };

    struct Shading {
        int pixelShader = -1, vertexShader = -1;
        std::vector<TextureSlot> textures;
        std::uint32_t samplers = 0; // Declared sampler slots.
        bool readsFrameDepth = false;
        std::uint8_t sceneColorSlot = 0;             // Where it reads the picture behind it, 0 for nowhere.
        bool readsGlobals = false;                   // Constant buffer 2: the screen, depth, colour override and time.
        std::vector<std::array<float, 4>> constants; // Buffer 0 at time zero.
        std::vector<Moving> moving;
        int ambientRegister = -1; // Where a lit material's shader takes the light around it as diffuse times this colour; -1 for none.
        // Where it takes what lays a picture over the whole effect (GameShaders::PixelShader::screenPlaceBase), -1 for none.
        int screenPlaceRegister = -1, macroScalesRegister = -1;
        // Whether its constants are the same for every effect and moment.
        bool Constant() const {
            return moving.empty() && ambientRegister < 0 && macroScalesRegister < 0;
        }
    };

    struct Material {
        std::array<int, FactoryCount> shadings{-1, -1, -1, -1, -1, -1, -1, -1}; // In Look::shadings.
        Blend blend = Blend::Translucent;
        bool twoSided = false;
        bool ignoresDepth = false; // Drawn over whatever is nearer.
        // Read, and no cache the game takes it from holds shaders of its base material, so the game draws nothing of it either.
        bool uncompiled = false;
        std::vector<std::array<float, 2>> trimmed; // The corners of the convex piece drawn of a sprite's image, from 0 to 1; empty for all of it.
        std::shared_ptr<const GameShaders::UniformTable> table;
        GameShaders::ParameterValues values;
        std::string meshColor, meshDynamic;                                // The table's names for a mesh particle's colour and values, empty when unread.
        std::vector<MaterialCurves::Parameter> agingScalars, agingVectors; // A decal's, which change as it ages.
    };

    struct Look {
        std::vector<Material> materials; // As asked for.
        std::vector<Shading> shadings;
        std::vector<std::vector<std::uint8_t>> pixelShaders, vertexShaders;
        std::vector<bool> meshVertexShader; // Which layout each vertex shader reads.
        std::vector<StoredImage> textures;
    };

    struct Wanted {
        std::string material; // As the particle system names it.
        std::uint8_t factories = 0;
        std::string blend;   // The blend mode the tool read for it, which wins over the packages' when given.
        std::string package; // The file it lies in where that is another than the system's.
        // A decal's: the material its row names, of which `material` is a team's version, the file that lies in, and how far
        // before and behind itself it is drawn, in engine units.
        std::string rowMaterial, rowPackage;
        float reach = 0;
        bool ofMesh = false; // Its material is a mesh's, compiled for no decal.
    };

    // What some materials need of Startup.upk, the package every map loads and generic effects take their materials
    // from. Tempest's tool reads it, so this runs on the tool's thread; its tables and shader caches are read the first
    // time, which every other call then waits for, or ahead of need by ReadAhead. Null when Startup can't be read. What
    // `before` holds is in the answer too.
    struct Fetched;
    void ReadAhead(const GameFiles::Call& call);
    std::shared_ptr<const Fetched> Prefetch(const GameFiles::Call& call, const std::string& homePackage, const std::vector<std::string>& materials, int materialQuality, const std::shared_ptr<const Fetched>& before = nullptr);
    // Reads on this thread, any but the tool's, its images as textures gives and its shaders at the material quality
    // (PackageObjects::ReadMaterial's). Null when the package can't be read at all.
    std::shared_ptr<const Look> Read(const std::string& package, const std::vector<Wanted>& wanted, std::shared_ptr<const Fetched> startup, const Quality::TextureSizing& textures, int materialQuality);
    // Lets go of what is kept between systems.
    void Forget();

    // Buffer 0 for a draw as the game's clock stands at `seconds`. meshColor and meshDynamic are a mesh particle's own, or
    // null. scratch keeps its allocations between calls.
    void Constants(const Material& material, const Shading& shading, float seconds, const std::array<float, 4>* meshColor, const std::array<float, 4>* meshDynamic, GameShaders::ParameterValues& scratch, std::vector<std::array<float, 4>>& out);
    // Buffer 0 for a decal laid `age` seconds ago, as the game's clock stands at `seconds`. `opacity` is what fades it when
    // its effect stops (the material's Alpha), null for what the material has it at.
    void DecalConstants(const Material& material, const Shading& shading, float seconds, float age, const float* opacity, GameShaders::ParameterValues& scratch, std::vector<std::array<float, 4>>& out);
} // namespace MatchLedger::EffectLook
