#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include "src/Game/GamePackage.h"

// The game's compiled materials as a package's shader cache and the shader code
// stores hold them. Everything is read in sequence, as the engine wrote it, with
// every count and offset checked, so changed data is refused and not guessed at.
namespace MatchLedger::GameShaders {
    using Bytes = std::vector<std::uint8_t>;

    struct Guid {
        std::array<std::uint8_t, 16> bytes{};
        friend bool operator==(const Guid&, const Guid&) = default;
    };

    struct GuidHash {
        std::size_t operator()(const Guid& guid) const noexcept;
    };

    // How a placed mesh is lit, which picks one of a material's pixel shaders.
    enum class LightPolicy : std::uint8_t {
        None,
        Vertex,
        Texture,
        SimpleTexture
    };

    inline constexpr std::size_t LightPolicyCount = 4;

    // The particle vertex factories an effect's material is compiled for, each with its own unlit pixel shader.
    enum class ParticleFactory : std::uint8_t {
        Sprite,
        SubUv,
        SpriteDynamic,
        SubUvDynamic,
        Trail,
        TrailDynamic,
        PointSprite
    };

    inline constexpr std::size_t ParticleFactoryCount = 7;

    // A material's constant, worked out from parameters when a shader is bound.
    struct Expression {
        enum class Kind : std::uint8_t {
            Constant,
            VectorParameter,
            ScalarParameter,
            Texture,
            TextureParameter,
            Append,
            FoldedMath,
            Time,
            Periodic,
            Frac,
            Floor,
            Ceil,
            Abs,
            SquareRoot,
            Length,
            Sine,
            Clamp,
            Min,
            Max
        };

        Kind kind = Kind::Constant;
        int a = -1, b = -1, c = -1;   // Other nodes of the same table.
        int number = 0;               // Append's width, math's operation, sine's cosine flag, a texture's place.
        std::array<float, 4> value{}; // Constant or parameter default.
        std::string name;             // Parameter name.
    };

    struct UniformTable {
        std::vector<Expression> nodes;
        std::vector<int> vectors, scalars, textures, cubes; // Roots, in the order the shaders count them.
    };

    struct ParameterValues {
        std::unordered_map<std::string, float> scalars;
        std::unordered_map<std::string, std::array<float, 4>> vectors;
        float time = 0;                         // Seconds. Read from the values Evaluate is given, never from those under them.
        const ParameterValues* under = nullptr; // Asked for what these don't have.
    };

    // What Blob keeps of them: `under` points at a draw's own values and is null in any that are kept.
    template<typename Archive, typename Values>
        requires std::same_as<std::remove_const_t<Values>, ParameterValues>
    void BlobFields(Archive& archive, Values& values) {
        archive(values.scalars, values.vectors, values.time);
    }

    // Always an answer: odd input gives zeros.
    std::array<float, 4> Evaluate(const UniformTable& table, int root, const ParameterValues& values);
    // Whether the value under root changes with the time, or with a parameter of this name.
    bool ReadsTime(const UniformTable& table, int root);
    bool ReadsVector(const UniformTable& table, int root, const std::string& name);
    bool ReadsScalar(const UniformTable& table, int root, const std::string& name);
    // Where a shader's constant block holds one of its table's roots: a whole register, or one lane of it.
    struct PlacedRoot {
        std::uint32_t reg = 0;
        int lane = -1; // -1 for the whole register.
        int root = 0;
    };

    // Works each root out again into a block's registers, as of these values.
    void Rewrite(const UniformTable& table, std::span<const PlacedRoot> roots, const ParameterValues& values, std::span<std::array<float, 4>> constants);
    // Two maps' instances name a parameter "Diffuse " where the compiled table has "Diffuse", and
    // without the match their trees would show the master material's sample texture.
    std::string WithoutTrailingSpaces(std::string name);

    struct Parameter {
        std::uint32_t expression = 0;
        std::uint16_t base = 0;  // Byte offset in constant buffer 0, or a texture slot.
        std::uint16_t count = 0; // Bytes, or textures.
        std::uint16_t extra = 0; // Buffer, or sampler slot.
    };

    struct PixelShader {
        Guid guid;
        std::vector<std::uint8_t> code; // A shader container when the cache holds the code itself, else empty.
        std::vector<Parameter> scalars, vectors, textures, cubes;
        bool hasLightMap = false;
        std::uint16_t lightMapSlot = 0, lightMapSlots = 0, lightMapSampler = 0;
        std::uint16_t lightMapScaleBase = 0, lightMapScaleBytes = 0;
        std::uint16_t ambientBase = 0; // Zero when the shader has no ambient colour.
        // Where the shader reads its placement's middle and radius in game units, as water scales its
        // ripples by the radius. Zero when it doesn't.
        std::uint16_t objectBoundsBase = 0;
        std::uint16_t cameraPlaceBase = 0; // Where it reads the camera's place, in game units. Zero when it doesn't.
        // A skinned shader's one light: its colour's register byte offset, then its seven harmonics registers'.
        std::uint16_t lightColorBase = 0, harmonicsBase = 0;
        // A skinned sky light shader's upper and lower sky colours' instead of harmonics. Its sky light counts as much as
        // the w of its ambient colour.
        std::uint16_t upperSkyBase = 0, lowerSkyBase = 0;
        bool lit = true; // False for a skinned shader with no light, which has neither.
        // Where a decal's shader reads how far before and behind the decal it still draws, in game units.
        std::optional<std::uint16_t> decalPlanesBase;
        // Where one that lays a picture over the whole of an effect reads that effect's place on the screen, and what turns
        // the distance from there into the picture's (ObjectNDCPosition and ObjectMacroUVScales).
        std::optional<std::uint16_t> screenPlaceBase, macroScalesBase;
    };

    struct MaterialMap {
        std::string name;
        std::optional<UniformTable> table; // Empty when an expression is one this reader doesn't know.
        std::string unknownExpression;
        std::array<std::optional<PixelShader>, LightPolicyCount> shaders;             // For the static mesh vertex factory.
        std::array<std::optional<PixelShader>, ParticleFactoryCount> particleShaders; // Unlit.
        // For the skinned mesh vertex factory, lit as a character's light environment lights it: one light and harmonics.
        std::optional<PixelShader> skinnedShader;
        // The same lit by one light and a sky light, as the engine lights characters with SHSecondaryLighting off.
        std::optional<PixelShader> skinnedSkyShader;
        // For the skinned mesh vertex factory with no light, as an unlit effect material laid over a model is compiled.
        std::optional<PixelShader> unlitSkinnedShader;
        // Unlit, for the vertex factory that projects a decal onto a static mesh.
        std::optional<PixelShader> decalShader;
    };

    // What the engine finds a material's compiled shaders by: its base material's id and the values of its static
    // switches, masks and the like, each by expression. Not the material's own id, which an instance copied from
    // another keeps. Names are left out, as they index each package's own table.
    using Permutation = std::string;
    // As instances and shader caches store one. Empty, with the reader failed, when it doesn't add up.
    Permutation ReadPermutation(GamePackage::Reader& reader);
    // A material's own, which has no static parameters.
    Permutation PermutationOf(const Guid& material);
    using MaterialMaps = std::unordered_map<Permutation, MaterialMap>;

    enum class CacheResult {
        Read,
        OtherPlatform, // Valid, and for another renderer.
        Unreadable
    };

    // Adds a package's cache export to maps. The first map of an id stays.
    CacheResult ReadCache(std::span<const std::uint8_t> exportData, const std::vector<std::string>& names, MaterialMaps& maps);

    // What a compiled pixel shader declares.
    struct ShaderInput {
        std::string semantic; // Upper case.
        unsigned index = 0, reg = 0;
        std::uint8_t used = 0; // The components the code reads, by bit.
    };

    struct ShaderDeclarations {
        std::vector<ShaderInput> inputs;                                                   // In register order, without system values.
        std::uint32_t textures2d = 0, texturesCube = 0, samplers = 0, constantBuffers = 0; // Bits by slot.
        unsigned buffer0Registers = 0;
    };

    // Empty when the bytes aren't a whole shader container.
    std::optional<ShaderDeclarations> ReadDeclarations(std::span<const std::uint8_t> container);

    // Takes the code of the wanted shaders from the store files, patches first. Code comes
    // back as a shader container; a shader in no store stays out of the result. False when a
    // store is missing or its header isn't the known one, which leaves the result unusable.
    bool ReadCode(const std::filesystem::path& folder, const std::vector<Guid>& wanted, std::unordered_map<Guid, Bytes, GuidHash>& code);
} // namespace MatchLedger::GameShaders
