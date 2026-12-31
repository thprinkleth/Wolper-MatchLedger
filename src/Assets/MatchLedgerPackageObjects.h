#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "Assets/MatchLedgerGameShaders.h"
#include "Product/MatchLedgerQuality.h"
#include "Support/MatchLedgerImage.h"
#include "src/Game/GamePackage.h"

// Objects of the game's map packages, read as the engine wrote them: a header,
// tagged properties and then the class's own data. Any read that doesn't add up
// gives no object, and the caller works without it.
namespace MatchLedger::PackageObjects {
    using Bytes = std::vector<std::uint8_t>;

    struct Property {
        std::string name, type;
        std::string detail; // The enum or struct a value belongs to.
        std::span<const std::uint8_t> value;
        bool flag = false; // A bool's value, which is kept in the tag.
        int element = 0;   // Its place in a fixed-size array, each of whose elements is a property of its own.
    };

    // The full path of what a package index names, in the package or imported, as the game has it. Empty for none.
    std::string PathOf(const GamePackage::Package& package, std::int32_t index);

    // False when the list doesn't end where it should. Leaves the reader on what follows it.
    bool ReadProperties(const GamePackage::Package& package, GamePackage::Reader& reader, const std::function<void(const Property&)>& visit);
    // An array of structs: each element's members, then endOfElement.
    void ReadList(const GamePackage::Package& package, const Property& property, const std::function<void(const Property&)>& visit, const std::function<void()>& endOfElement);
    // The tagged properties of a plain object, one that is neither a component nor an actor.
    bool ReadObjectProperties(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data, const std::function<void(const Property&)>& visit);
    bool ReadComponentProperties(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data, const std::function<void(const Property&)>& visit);
    // An actor's, after its state frame. False for one whose script is mid-call.
    bool ReadActorProperties(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data, const std::function<void(const Property&)>& visit);

    struct MeshSection {
        std::int32_t material = 0; // Package index in the mesh's package.
        std::int32_t slot = 0;     // A placement's material overrides are by this number.
        std::uint32_t firstIndex = 0, triangles = 0;
        bool collides = false; // Part of the triangles the engine traces against, and so of what its decals lie on.
    };

    // The first level of detail. Spans point into data.
    struct Mesh {
        Bytes data;
        std::vector<MeshSection> sections;
        std::uint32_t vertices = 0, uvSets = 0, vertexStride = 0;
        bool fullPrecisionUvs = false;
        // The engine's default is 0, which packages leave out; most meshes save 1.
        int lightMapUvSet = 0;
        std::array<float, 3> boundsOrigin{}; // The engine's own sphere around the mesh.
        float boundsRadius = 0;
        std::span<const std::uint8_t> positions, vertexData, colors, indices;
        std::uint32_t indexBytes = 2;
    };

    std::optional<Mesh> ReadMesh(const GamePackage::Package& package, const GamePackage::Export& entry, Bytes data);

    // The package index of a static mesh's RB_BodySetup, whose simple shapes are all of the mesh that players and the
    // camera collide with. Zero for a mesh that stops neither.
    std::int32_t ReadBodySetupIndex(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data);
    // Those shapes as triangles, three corners each, in the mesh's own space. No spheres or capsules, which no Siege map has.
    std::vector<std::array<float, 9>> ReadBodySetup(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data);

    enum class LightKind : std::uint8_t {
        None,
        Vertex,
        Texture
    };

    // A placed mesh's first level of detail. Spans point into data.
    struct Component {
        Bytes data;
        LightKind light = LightKind::None;
        std::array<std::int32_t, 3> pages{}; // Package indices of light map textures.
        std::array<std::array<float, 3>, 3> scales{};
        std::array<float, 2> uvScale{1, 1}, uvBias{};
        std::span<const std::uint8_t> samples;
        std::uint32_t sampleCount = 0;
        std::span<const std::uint8_t> colors;
        std::uint32_t colorCount = 0;
    };

    std::optional<Component> ReadComponent(const GamePackage::Package& package, const GamePackage::Export& entry, Bytes data);

    using ScalarParameters = std::vector<std::pair<std::string, float>>;
    using VectorParameters = std::vector<std::pair<std::string, std::array<float, 4>>>;

    // Values an instance keeps under a name, which the game's scripts lay over its own together (StateParameters).
    struct MaterialState {
        std::string name;
        ScalarParameters scalars;
        VectorParameters vectors;
    };

    struct Material {
        std::int32_t parent = 0; // Package index.
        ScalarParameters scalars;
        VectorParameters vectors;
        std::vector<MaterialState> states;
        std::vector<std::pair<std::string, std::int32_t>> textures; // Package indices.
        std::string blendMode;                                      // Empty when this object doesn't set it.
        std::optional<bool> twoSided, depthFirst;                   // depthFirst: bUseLitTranslucencyDepthPass.
        bool ignoresDepth = false;                                  // bDisableDepthTest, which no instance sets.
        bool mixesItself = false;                                   // bUseOneLayerDistortion, which none sets either.
        bool hasResource = false;
        bool usesSceneColor = false, usesSceneDepth = false; // The compiled resource's, as its shaders read the frame behind.
        std::vector<std::array<float, 2>> trimmed;           // TrimmedVertices, empty when this object doesn't set them.
        GameShaders::Permutation permutation;
        std::vector<std::int32_t> uniformTextures; // Package indices.
        int blendOverride = -1;
    };

    // The compiled resource the engine draws at a material quality (MaterialQualityLevel: 0 high, 1 low, 2 medium), when
    // the object has one: that quality's for a material with a quality switch, else the highest.
    std::optional<Material> ReadMaterial(const GamePackage::Package& package, const GamePackage::Export& entry, const Bytes& data, bool isInstance, int quality = 0);

    // A level's world settings for the picture, with the engine's values where the map stores none.
    struct WorldTone {
        std::array<float, 3> highlights{1, 1, 1}, midtones{1, 1, 1}, shadows{}, colorize{1, 1, 1};
        float desaturation = 0;
        std::int32_t lookupTable = 0; // Package index. Zero when the map names none.
        bool bloom = true;
        float bloomScale = 0.4f, bloomThreshold = 1, bloomBlendThreshold = 10, bloomKernel = 16;
        std::array<std::uint8_t, 4> bloomTint{255, 255, 255, 0}; // Blue, green, red, alpha.
        bool hasSettings = false;                                // Other levels of a map keep a world info without them.
    };

    std::optional<WorldTone> ReadWorldTone(const GamePackage::Package& package, const GamePackage::Export& entry, const Bytes& data);

    // An exponential height fog component, with the engine's values where the map stores none.
    struct HeightFog {
        bool enabled = true;
        float height = 0, density = 0.02f, falloff = 0.2f, maxOpacity = 1, startDistance = 0, terminatorAngle = 45;
        float oppositeBrightness = 0.2f, lightBrightness = 1;
        std::array<std::uint8_t, 4> oppositeColor{255, 208, 177, 0}, lightColor{41, 212, 245, 0}; // Blue, green, red, alpha.
        std::array<float, 3> lightDirection{0, 0, 1};                                             // Its own where told to use it, else straight up.
    };

    std::optional<HeightFog> ReadHeightFog(const GamePackage::Package& package, const GamePackage::Export& entry, const Bytes& data);

    // How the engine sizes a texture: its LOD group, its own bias and its largest side as the files hold it.
    struct TextureLod {
        std::size_t group = 0; // TEXTUREGROUP_World unless the texture or its class says otherwise.
        int bias = 0;
        unsigned surface = 0;
    };

    // A texture object's, from its properties. Without them, its class's defaults.
    TextureLod ReadTextureLod(const GamePackage::Package& package, const GamePackage::Export& entry, std::span<const std::uint8_t> data);
    // The largest side a texture is read at: as the game streams it with its groups, as
    // FTextureLODSettings::CalculateLODBias does, and never wider than the sizing's largest.
    unsigned LargestSize(const Quality::TextureSizing& sizing, const TextureLod& lod);

    // The package indices of a reflection cube's six faces, each a texture of its own, and the cube's own sizing, which
    // the engine reads its faces by.
    struct CubeFaces {
        std::array<std::int32_t, 6> faces{};
        TextureLod lod;
    };

    std::optional<CubeFaces> ReadCubeFaces(const GamePackage::Package& package, const GamePackage::Export& entry, const Bytes& data);

    // Reads textures at the sizes wanted, from the package or the shared texture
    // files. Holds those files open, and the index of what's in them.
    class TextureFiles {
    public:
        explicit TextureFiles(std::filesystem::path folder);
        ~TextureFiles();
        TextureFiles(const TextureFiles&) = delete;
        TextureFiles& operator=(const TextureFiles&) = delete;
        // packageName names the package when the texture's path needs it. sizedBy's group and bias stand in for the
        // texture's own, as a cube's do for its faces.
        std::optional<StoredImage> Read(const GamePackage::Package& package, const std::string& packageName, const GamePackage::Export& entry, const Bytes& data, const Quality::TextureSizing& sizing, const std::optional<TextureLod>& sizedBy = std::nullopt);

    private:
        struct IndexEntry {
            std::int32_t size = 0, offset = 0, sizeOnDisk = 0;
            std::string file;
        };

        struct Index {
            Bytes bytes;
            std::unordered_map<GameShaders::Guid, std::size_t, GameShaders::GuidHash> textureAt;
            std::unordered_map<GameShaders::Guid, std::string, GameShaders::GuidHash> fileNames;
        };

        static std::shared_ptr<const Index> ReadIndex(const std::filesystem::path& folder);
        static std::shared_ptr<const Index> SharedIndex(const std::filesystem::path& folder);
        std::optional<IndexEntry> Find(const GameShaders::Guid& texture, int mip);
        std::optional<Bytes> ReadFromFile(const IndexEntry& entry, std::uint32_t flags);
        std::filesystem::path folder_;
        std::shared_ptr<const Index> index_;
        std::map<std::string, std::ifstream> files_;
    };
} // namespace MatchLedger::PackageObjects
