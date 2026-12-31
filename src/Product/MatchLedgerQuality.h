#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

// Replay 3D view quality preferences, live game graphics readings, and resolved
// rendering/asset parameters. Safe on any thread except PollLiveVideoSettings (game thread).
namespace MatchLedger::Quality {

    enum class Preset : std::uint8_t {
        MatchGame,
        Low,
        Medium,
        High,
        Custom
    };

    // The engine's texture LOD groups, TEXTUREGROUP_World to TEXTUREGROUP_UIStreamable in Texture.uc's order, which is
    // also the order of GSystemSettings' table of them.
    constexpr std::size_t TextureGroupCount = 34;

    // One group's limits as the engine keeps them: sizes as mip counts, 1 << minMips to 1 << maxMips.
    struct TextureGroup {
        std::uint8_t minMips = 0;
        std::uint8_t maxMips = 12;
        std::int8_t lodBias = 0;

        bool operator==(const TextureGroup&) const = default;
    };

    using TextureGroups = std::array<TextureGroup, TextureGroupCount>;

    // A group's place by its lowercase enum name, "texturegroup_world" for the first.
    std::optional<std::size_t> TextureGroupIndex(std::string_view lowerName);

    // How large textures are read: none wider than largest, and with groups each at the size the game gives a texture
    // of its group.
    struct TextureSizing {
        unsigned largest = 4096;
        std::optional<TextureGroups> groups;

        bool operator==(const TextureSizing&) const = default;
    };

    struct LiveGame {
        bool valid = false;
        int worldDetail = 2;
        int shadowDetail = 2;
        int textureDetail = 2;
        int antiAliasing = 2;
        int resolutionScale = 100;
        int skeletalLodBias = 0;
        // The engine's own system settings, which the game draws by.
        std::optional<TextureGroups> textureGroups;
        int detailMode = 2;
        int particleLodBias = 0;
        int maxAnisotropy = 4;
        bool fog = true;
        bool dynamicDecals = true;
        int maxActiveDecals = 50;
        bool dropShadows = true;
        int materialQuality = 0;
        bool shSecondaryLighting = true;
        bool dynamicLights = true;
        bool speedTreeWind = true;
        bool bloom = true;

        bool operator==(const LiveGame&) const = default;
    };

    struct Levels {
        int renderScalePercent = 100;
        int antiAliasing = 1;
        int shadows = 1;
        int characterModels = 0;
        int characterTextures = 1;
        int mapTextures = 1;
        int mapLighting = 1;

        bool operator==(const Levels&) const = default;
    };

    struct Settings {
        int renderScalePercent = 100;
        unsigned msaaSamples = 4;
        unsigned shadowAtlasSize = 4096;
        int characterLod = 1;
        unsigned characterTextureSize = 256;
        unsigned handsTextureSize = 512;
        unsigned mapLayerTextureSize = 512;
        unsigned mapLightMapSize = 4096;
        unsigned mapCubeFaceSize = 256;
        unsigned effectTextureSize = 512;
        unsigned overlayTextureSize = 256;
        // Like the game: every texture at the size the game gives its group, and what the game leaves out left out.
        std::optional<TextureGroups> textureGroups;
        int detailMode = 2;
        int particleLodBias = 0;
        unsigned maxAnisotropy = 4;
        bool fog = true;
        bool dynamicDecals = true;
        int maxActiveDecals = 50; // The most that shots leave on the map at once.
        bool dropShadows = false; // A round shadow under everyone's feet, the game's while it casts none.
        // The engine's MaterialQualityLevel: 0 high, 1 low, 2 medium, which materials with a quality switch draw at.
        int materialQuality = 0;
        // The engine's SHSecondaryLighting: characters lit by harmonics, else by a sky light.
        bool shSecondaryLighting = true;
        // The engine's DynamicLights: without them only the sky lights reach what has no light environment, as projectiles.
        bool dynamicLights = true;
        // Whether maps get their levels of added detail. The engine's SpeedTreeWind says so: it is off in the game's two lowest
        // world details, and with settings of one's own the game goes by it alone.
        bool detailLevels = true;
        bool bloom = true; // The light round what is bright, which the game's two lowest world details leave out as well.

        TextureSizing Textures(unsigned largest) const {
            return {largest, textureGroups};
        }

        bool operator==(const Settings&) const = default;
    };

    void SetPreset(Preset preset);
    Preset CurrentPreset();
    void SetCustomLevels(const Levels& levels);
    Levels CustomLevels();
    void SetLiveGame(const LiveGame& live);

    // Samples Paladins' live video settings from UTgSettingsManager and [SystemSettings]. Game thread only.
    void PollLiveVideoSettings(std::uint64_t nowMs);

    // The [SystemSettings] section of a ChaosSystemSettings.ini, read as the engine reads it at start-up.
    std::optional<LiveGame> ReadSystemSettingsIni(const std::filesystem::path& path);

    // While a clip is drawn, the picture has its whole size and the smoothest edges at every level: nobody waits on its
    // frame rate.
    void SetDrawingClip(bool drawing);

    // A ceiling on every level's resolution, for the browser viewer on a graphics card that can't keep up.
    void SetMostRenderScale(int percent);

    Levels EffectiveLevels();
    Settings Effective();

} // namespace MatchLedger::Quality
