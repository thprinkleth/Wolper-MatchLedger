#include "Product/MatchLedgerQuality.h"

#ifdef _WIN32
#include <windows.h>

#include <shellapi.h>
#include <shlobj.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#ifdef _WIN32
#include "Capture/MatchLedgerGameReads.h"
#endif

namespace MatchLedger::Quality {
    namespace {

        constexpr unsigned MsaaSamples[] = {1, 2, 4};
        constexpr unsigned ShadowAtlasSizes[] = {0, 2048, 4096};
        constexpr int CharacterLods[] = {1, 0};
        // The highest texture level takes every image at the size the game's files hold it, which is what the game's own
        // highest texture detail shows: 2048 for champions and their weapons.
        constexpr unsigned FullSize = 4096;
        constexpr unsigned CharacterTextureSizes[] = {128, 256, FullSize};
        constexpr unsigned HandsTextureSizes[] = {256, 512, FullSize};
        constexpr unsigned MapLayerTextureSizes[] = {256, 512, FullSize};
        constexpr unsigned MapLightMapSizes[] = {1024, 2048, 4096};
        constexpr unsigned MapCubeFaceSizes[] = {128, 128, 256};
        // Of what a settings file can ask for. The game's own presets have 50 at most.
        constexpr int MostActiveDecals = 1000;

        constexpr std::string_view TextureGroupNames[TextureGroupCount] = {"world",
                                                                           "worldnormalmap",
                                                                           "worldspecular",
                                                                           "character",
                                                                           "characternormalmap",
                                                                           "characterspecular",
                                                                           "weapon",
                                                                           "weaponnormalmap",
                                                                           "weaponspecular",
                                                                           "vehicle",
                                                                           "vehiclenormalmap",
                                                                           "vehiclespecular",
                                                                           "cinematic",
                                                                           "effects",
                                                                           "effectsnotfiltered",
                                                                           "skybox",
                                                                           "ui",
                                                                           "lightmap",
                                                                           "rendertarget",
                                                                           "mobileflattened",
                                                                           "procbuilding_face",
                                                                           "procbuilding_lightmap",
                                                                           "shadowmap",
                                                                           "colorlookuptable",
                                                                           "terrain_heightmap",
                                                                           "terrain_weightmap",
                                                                           "imagebasedreflection",
                                                                           "bokeh",
                                                                           "npc",
                                                                           "npcnormalmap",
                                                                           "npcspecular",
                                                                           "worlddetail",
                                                                           "titlescreenpreview",
                                                                           "uistreamable"};

        std::atomic<std::uint8_t> presetValue{static_cast<std::uint8_t>(Preset::MatchGame)};
        std::atomic<bool> drawingClip{false};
        std::atomic<int> mostRenderScale{100};
        std::mutex stateMutex;
        LiveGame liveGame;
        Levels customLevels;

#ifdef _WIN32
        // Where the engine keeps the system settings the "Like the game" preset follows, found through Paladins.exe's static
        // [SystemSettings] table. The texture groups sit just before OnlyStreamInTextures in GSystemSettings.
        struct SystemSettingGlobals {
            bool scanned = false;
            const volatile LONG* detailMode = nullptr;
            const volatile LONG* dynamicShadows = nullptr;
            const volatile LONG* maxMultiSamples = nullptr;
            const volatile LONG* skeletalLodBias = nullptr;
            const volatile float* screenPercentage = nullptr;
            const volatile LONG* particleLodBias = nullptr;
            const volatile LONG* maxAnisotropy = nullptr;
            const volatile LONG* allowFog = nullptr;
            const volatile LONG* dynamicDecals = nullptr;
            const volatile LONG* maxActiveDecals = nullptr;
            const volatile LONG* dropShadows = nullptr;
            const volatile LONG* materialQuality = nullptr;
            const volatile LONG* shSecondaryLighting = nullptr;
            const volatile LONG* dynamicLights = nullptr;
            const volatile LONG* speedTreeWind = nullptr;
            const volatile LONG* bloom = nullptr;
            const volatile BYTE* textureGroups = nullptr;
        };

        SystemSettingGlobals systemSettingGlobals;
        const UTgSettingsManager* cachedSettingsManager = nullptr;
        std::uint64_t lastVideoSettingsPoll = 0;
        LiveGame lastLiveVideoSettings;
        GameReads::ClassName settingsManagerClass{"TgSettingsManager"};
        GameReads::ClassName settingClass{"TgSetting"};

        struct IniReading {
            FILETIME written{};
            std::optional<LiveGame> live;
        };

        IniReading iniReading;
#endif

        template<typename T, std::size_t Count>
        int ClampedLevel(const T (&)[Count], int level) {
            return std::clamp(level, 0, static_cast<int>(Count) - 1);
        }

        template<typename T, std::size_t Count>
        T AtLevel(const T (&values)[Count], int level) {
            return values[ClampedLevel(values, level)];
        }

        int QuantizedScale(int percent) {
            const int clamped = std::clamp(percent, 50, 100);
            return ((clamped + 2) / 5) * 5;
        }

        Levels ForPreset(Preset preset) {
            switch (preset) {
                case Preset::Low:
                    return {70, 0, 0, 0, 0, 0, 0};
                case Preset::High:
                    return {100, 2, 2, 1, 2, 2, 2};
                case Preset::Medium:
                case Preset::MatchGame:
                default:
                    return {};
            }
        }

        Levels FromLiveGame(const LiveGame& live) {
            Levels out;
            out.renderScalePercent = QuantizedScale(live.resolutionScale);
            out.antiAliasing = std::clamp(live.antiAliasing, 0, 2);
            out.shadows = std::clamp(live.shadowDetail - 1, 0, 2);
            out.characterModels = live.skeletalLodBias <= 0 ? 1 : 0;
            out.characterTextures = std::clamp(live.textureDetail - 1, 0, 2);
            out.mapTextures = std::clamp(live.textureDetail - 1, 0, 2);
            out.mapLighting = std::clamp(live.worldDetail - 1, 0, 2);
            return out;
        }

        LiveGame CurrentLiveGame() {
            std::scoped_lock lock(stateMutex);
            return liveGame;
        }

        Levels Resolve(Preset preset, const Levels& custom, const LiveGame& live) {
            if (preset == Preset::Custom) return custom;
            if (preset == Preset::MatchGame && live.valid) return FromLiveGame(live);
            return ForPreset(preset);
        }

        Settings SettingsFor(const Levels& levels) {
            Settings out;
            out.renderScalePercent = QuantizedScale(levels.renderScalePercent);
            out.msaaSamples = AtLevel(MsaaSamples, levels.antiAliasing);
            out.shadowAtlasSize = AtLevel(ShadowAtlasSizes, levels.shadows);
            out.characterLod = AtLevel(CharacterLods, levels.characterModels);
            out.characterTextureSize = AtLevel(CharacterTextureSizes, levels.characterTextures);
            out.handsTextureSize = AtLevel(HandsTextureSizes, levels.characterTextures);
            out.mapLayerTextureSize = AtLevel(MapLayerTextureSizes, levels.mapTextures);
            out.mapLightMapSize = AtLevel(MapLightMapSizes, levels.mapLighting);
            out.mapCubeFaceSize = AtLevel(MapCubeFaceSizes, levels.mapLighting);
            out.bloom = levels.mapLighting > 0;
            return out;
        }

        // What the engine itself draws by. With its texture groups every texture takes the size the game gives it, so
        // the per-kind sizes stop limiting any.
        void FollowSystemSettings(const LiveGame& live, Settings& out) {
            out.detailMode = live.detailMode;
            out.particleLodBias = live.particleLodBias;
            out.maxAnisotropy = static_cast<unsigned>(std::clamp(live.maxAnisotropy, 0, 16));
            out.fog = live.fog;
            out.dynamicDecals = live.dynamicDecals;
            out.maxActiveDecals = live.maxActiveDecals;
            out.dropShadows = live.dropShadows && !out.shadowAtlasSize;
            out.materialQuality = live.materialQuality;
            out.shSecondaryLighting = live.shSecondaryLighting;
            out.dynamicLights = live.dynamicLights;
            out.detailLevels = live.speedTreeWind;
            out.bloom = live.bloom;
            if (!live.textureGroups) return;
            out.textureGroups = live.textureGroups;
            out.characterTextureSize = out.handsTextureSize = out.mapLayerTextureSize = out.mapLightMapSize = out.mapCubeFaceSize = FullSize;
            out.effectTextureSize = out.overlayTextureSize = FullSize;
        }

        std::string LowerText(std::string_view text) {
            std::string out(text);
            std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        std::string_view Trimmed(std::string_view text) {
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
                text.remove_prefix(1);
            while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
                text.remove_suffix(1);
            return text;
        }

        // As FTextureLODGroup's: a size's mip count rounded up.
        std::uint8_t MipsOf(long size) {
            std::uint8_t mips = 0;
            while (mips < 15 && (1l << mips) < size)
                ++mips;
            return mips;
        }

        // "(MinLODSize=64,MaxLODSize=512,...,LODBias=1,...)": the keys the engine reads, the others left.
        std::optional<TextureGroup> ParseTextureGroup(std::string_view value) {
            TextureGroup group;
            bool sized = false;
            value = Trimmed(value);
            if (value.starts_with('(')) value.remove_prefix(1);
            if (value.ends_with(')')) value.remove_suffix(1);
            while (!value.empty()) {
                const std::size_t comma = value.find(',');
                const std::string_view pair = value.substr(0, comma);
                value = comma == std::string_view::npos ? std::string_view{} : value.substr(comma + 1);
                const std::size_t equals = pair.find('=');
                if (equals == std::string_view::npos) continue;
                const std::string key = LowerText(Trimmed(pair.substr(0, equals)));
                const long number = std::strtol(std::string(Trimmed(pair.substr(equals + 1))).c_str(), nullptr, 10);
                if (key == "minlodsize") group.minMips = MipsOf(number);
                if (key == "maxlodsize") {
                    group.maxMips = MipsOf(number);
                    sized = true;
                }
                if (key == "lodbias") group.lodBias = static_cast<std::int8_t>(std::clamp(number, -16l, 16l));
            }
            if (!sized) return std::nullopt;
            return group;
        }

        bool IniFlag(std::string_view value) {
            const std::string lower = LowerText(Trimmed(value));
            return lower == "true" || lower == "1" || lower == "yes";
        }

        int IniNumber(std::string_view value) {
            return static_cast<int>(std::lround(std::strtod(std::string(Trimmed(value)).c_str(), nullptr)));
        }

#ifdef _WIN32
        bool InImage(const BYTE* at, const BYTE* base, const BYTE* end, std::size_t bytes) noexcept {
            return at >= base && at + bytes <= end;
        }

        // The first entry naming DetailMode: the table's own name string comes first in the image.
        const BYTE* FindSettingTableEntry(const BYTE* base, const BYTE* end) noexcept {
            static constexpr wchar_t Anchor[] = L"DetailMode";
            const auto* target = reinterpret_cast<const BYTE*>(Anchor);
            for (const BYTE* text = std::search(base, end, target, target + sizeof(Anchor)); text != end; text = std::search(text + 2, end, target, target + sizeof(Anchor))) {
                // The whole name, not the end of a longer one.
                if (text >= base + 2 && (text[-2] != 0 || text[-1] != 0)) continue;
                for (const BYTE* at = base; at + 2 * sizeof(void*) <= end; at += 4) {
                    if (*reinterpret_cast<const BYTE* const*>(at) != text) continue;
                    if (InImage(*reinterpret_cast<const BYTE* const*>(at + sizeof(void*)), base, end, sizeof(LONG))) return at;
                }
            }
            return nullptr;
        }

        // Paladins.exe's static [SystemSettings] table: 44-byte entries, the name's address first and the value's after it.
        void ScanSystemSettingGlobals() noexcept {
            if (systemSettingGlobals.scanned) return;
            systemSettingGlobals.scanned = true;
            __try {
                const auto* base = reinterpret_cast<const BYTE*>(GetModuleHandleW(L"Paladins.exe"));
                if (!base) return;
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
                if (nt->Signature != IMAGE_NT_SIGNATURE) return;
                const BYTE* const end = base + nt->OptionalHeader.SizeOfImage;
                const BYTE* const anchor = FindSettingTableEntry(base, end);
                if (!anchor) return;

                constexpr std::size_t EntryBytes = 44;
                constexpr int MostEntries = 512;
                const volatile LONG* onlyStreamInTextures = nullptr;
                const struct {
                    const wchar_t* name;
                    const volatile void** slot;
                } wanted[] = {
                    {L"DetailMode", reinterpret_cast<const volatile void**>(&systemSettingGlobals.detailMode)},
                    {L"DynamicShadows", reinterpret_cast<const volatile void**>(&systemSettingGlobals.dynamicShadows)},
                    {L"MaxMultiSamples", reinterpret_cast<const volatile void**>(&systemSettingGlobals.maxMultiSamples)},
                    {L"SkeletalMeshLODBias", reinterpret_cast<const volatile void**>(&systemSettingGlobals.skeletalLodBias)},
                    {L"ScreenPercentage", reinterpret_cast<const volatile void**>(&systemSettingGlobals.screenPercentage)},
                    {L"ParticleLODBias", reinterpret_cast<const volatile void**>(&systemSettingGlobals.particleLodBias)},
                    {L"MaxAnisotropy", reinterpret_cast<const volatile void**>(&systemSettingGlobals.maxAnisotropy)},
                    {L"bAllowFog", reinterpret_cast<const volatile void**>(&systemSettingGlobals.allowFog)},
                    {L"DynamicDecals", reinterpret_cast<const volatile void**>(&systemSettingGlobals.dynamicDecals)},
                    {L"MaxActiveDecals", reinterpret_cast<const volatile void**>(&systemSettingGlobals.maxActiveDecals)},
                    {L"bAllowDropShadows", reinterpret_cast<const volatile void**>(&systemSettingGlobals.dropShadows)},
                    {L"MaterialQualityLevel", reinterpret_cast<const volatile void**>(&systemSettingGlobals.materialQuality)},
                    {L"SHSecondaryLighting", reinterpret_cast<const volatile void**>(&systemSettingGlobals.shSecondaryLighting)},
                    {L"DynamicLights", reinterpret_cast<const volatile void**>(&systemSettingGlobals.dynamicLights)},
                    {L"SpeedTreeWind", reinterpret_cast<const volatile void**>(&systemSettingGlobals.speedTreeWind)},
                    {L"Bloom", reinterpret_cast<const volatile void**>(&systemSettingGlobals.bloom)},
                    {L"OnlyStreamInTextures", reinterpret_cast<const volatile void**>(&onlyStreamInTextures)},
                };
                for (const int direction : {-1, 1}) {
                    for (int step = direction < 0 ? 1 : 0; step < MostEntries; ++step) {
                        const BYTE* entry = anchor + static_cast<std::ptrdiff_t>(direction * step) * static_cast<std::ptrdiff_t>(EntryBytes);
                        if (!InImage(entry, base, end, 2 * sizeof(void*))) break;
                        const auto* name = *reinterpret_cast<const BYTE* const*>(entry);
                        const auto* value = *reinterpret_cast<const BYTE* const*>(entry + sizeof(void*));
                        if (!InImage(name, base, end, sizeof(wchar_t)) || !InImage(value, base, end, sizeof(LONG))) break;
                        for (const auto& each : wanted)
                            if (std::wcscmp(reinterpret_cast<const wchar_t*>(name), each.name) == 0) *each.slot = value;
                    }
                }
                // Each group is 32 bytes: its mip counts (minimum, maximum, the texture pack's maximum) and then its bias.
                constexpr std::size_t GroupTableBytes = TextureGroupCount * 32;
                if (onlyStreamInTextures && systemSettingGlobals.detailMode) {
                    const auto* groups = reinterpret_cast<const volatile BYTE*>(onlyStreamInTextures) - GroupTableBytes;
                    if (reinterpret_cast<const volatile BYTE*>(systemSettingGlobals.detailMode) < groups) systemSettingGlobals.textureGroups = groups;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }

        template<typename T>
        bool ReadVolatileGlobal(const volatile T* ptr, T* out) noexcept {
            if (!ptr) return false;
            __try {
                *out = *ptr;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadTextureGroups(const volatile BYTE* table, TextureGroups* out) noexcept {
            if (!table) return false;
            __try {
                for (std::size_t i = 0; i < TextureGroupCount; ++i) {
                    const auto* group = reinterpret_cast<const volatile LONG*>(table + i * 32);
                    const LONG minMips = group[0], maxMips = group[1], lodBias = group[3];
                    if (minMips < 0 || maxMips < minMips || maxMips > 15 || lodBias < -16 || lodBias > 16) return false;
                    (*out)[i] = {static_cast<std::uint8_t>(minMips), static_cast<std::uint8_t>(maxMips), static_cast<std::int8_t>(lodBias)};
                }
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        const UTgSettingsManager* FindSettingsManager() noexcept {
            __try {
                if (cachedSettingsManager && GameReads::Registered(cachedSettingsManager) && GameReads::OfClass(cachedSettingsManager, settingsManagerClass)) return cachedSettingsManager;
                cachedSettingsManager = nullptr;
                if (!UObject::GObjects) return nullptr;

                GameReads::Registry registry{};
                std::memcpy(&registry, UObject::GObjects, sizeof(registry));
                if (!registry.data || registry.count <= 0 || registry.count > 4000000) return nullptr;

                for (int i = registry.count - 1; i >= 0; --i) {
                    const UObject* object = UObject::GetGlobalObjects().GetByIndex(i);
                    if (!object || !GameReads::OfClass(object, settingsManagerClass)) continue;
                    if (GameReads::NameIs(object, "Default__TgSettingsManager")) continue;
                    cachedSettingsManager = static_cast<const UTgSettingsManager*>(object);
                    return cachedSettingsManager;
                }
                return nullptr;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                cachedSettingsManager = nullptr;
                return nullptr;
            }
        }

        bool ReadResolutionScalePercent(const UTgSetting* setting, int* outPercent) noexcept {
            __try {
                const float value = setting->m_fValue;
                if (!std::isfinite(value)) return false;
                if (value >= 25.0f && value <= 250.0f) {
                    *outPercent = static_cast<int>(std::lround(value));
                    return true;
                }
                if (value >= 0.25f && value <= 2.5f && setting->m_fMax <= 2.5f) {
                    *outPercent = static_cast<int>(std::lround(value * 100.0f));
                    return true;
                }

                GameReads::ArrayView<FOptionData> options{};
                std::memcpy(&options, &setting->m_Options, sizeof(options));
                const int index = static_cast<int>(std::lround(value));
                if (options.data && options.count > 0 && options.count <= 64 && index >= 0 && index < options.count) {
                    const float optionValue = options.data[index].fValue;
                    if (std::isfinite(optionValue)) {
                        if (optionValue >= 25.0f && optionValue <= 250.0f) {
                            *outPercent = static_cast<int>(std::lround(optionValue));
                            return true;
                        }
                        if (optionValue >= 0.25f && optionValue <= 2.5f) {
                            *outPercent = static_cast<int>(std::lround(optionValue * 100.0f));
                            return true;
                        }
                    }
                }
                return false;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadSettingsManagerVideo(const UTgSettingsManager* manager, LiveGame* out) noexcept {
            __try {
                GameReads::ArrayView<UTgSetting*> list{};
                std::memcpy(&list, &manager->m_Settings, sizeof(list));
                if (!list.data || list.count <= 0 || list.count > 512) return false;

                bool any = false;
                for (int i = 0; i < list.count; ++i) {
                    const UTgSetting* setting = list.data[i];
                    if (!setting || !GameReads::Registered(setting) || !GameReads::OfClass(setting, settingClass)) continue;
                    const auto type = static_cast<ESETTING_TYPE>(setting->m_eType);
                    const float value = setting->m_fValue;
                    if (!std::isfinite(value)) continue;

                    switch (type) {
                        case ESETTING_TYPE::SET_DETAILWORLD:
                            out->worldDetail = std::clamp(static_cast<int>(std::lround(value)), 0, 4);
                            any = true;
                            break;
                        case ESETTING_TYPE::SET_DETAILSHADOW:
                            out->shadowDetail = std::clamp(static_cast<int>(std::lround(value)), 0, 4);
                            any = true;
                            break;
                        case ESETTING_TYPE::SET_DETAILTEXTURE:
                            out->textureDetail = std::clamp(static_cast<int>(std::lround(value)), 0, 4);
                            any = true;
                            break;
                        case ESETTING_TYPE::SET_ANTIALIASING:
                            out->antiAliasing = std::clamp(static_cast<int>(std::lround(value)), 0, 3);
                            any = true;
                            break;
                        case ESETTING_TYPE::SET_RESOLUTIONSCALE: {
                            int percent = 100;
                            if (ReadResolutionScalePercent(setting, &percent)) {
                                out->resolutionScale = std::clamp(percent, 50, 100);
                                any = true;
                            }
                            break;
                        }
                        default:
                            break;
                    }
                }
                return any;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // The engine's values, as its system settings hold them now. False when none could be read.
        bool ReadSystemSettings(bool fromManager, LiveGame& live) {
            bool fromSystem = false;
            LONG value = 0;
            if (ReadVolatileGlobal(systemSettingGlobals.detailMode, &value) && value >= 0 && value <= 2) {
                live.detailMode = static_cast<int>(value);
                const int mapped = value == 0 ? 1 : value == 1 ? 2 : 3;
                if (!fromManager) {
                    live.worldDetail = mapped;
                    live.textureDetail = mapped;
                } else if (value == 0) {
                    live.worldDetail = (std::min)(live.worldDetail, 1);
                }
                fromSystem = true;
            }
            if (ReadVolatileGlobal(systemSettingGlobals.dynamicShadows, &value) && (value == 0 || value == 1)) {
                if (!fromManager) {
                    live.shadowDetail = value ? 2 : 0;
                } else if (value == 0) {
                    live.shadowDetail = 0;
                }
                fromSystem = true;
            }
            if (!fromManager && ReadVolatileGlobal(systemSettingGlobals.maxMultiSamples, &value) && value >= 1 && value <= 16) {
                live.antiAliasing = value <= 1 ? 0 : value <= 2 ? 1 : 2;
                fromSystem = true;
            }
            if (ReadVolatileGlobal(systemSettingGlobals.skeletalLodBias, &value) && value >= -4 && value <= 8) {
                live.skeletalLodBias = static_cast<int>(value);
                fromSystem = true;
            }
            if (ReadVolatileGlobal(systemSettingGlobals.particleLodBias, &value) && value >= -16 && value <= 64) live.particleLodBias = static_cast<int>(value);
            if (ReadVolatileGlobal(systemSettingGlobals.maxAnisotropy, &value) && value >= 0 && value <= 64) live.maxAnisotropy = static_cast<int>(value);
            if (ReadVolatileGlobal(systemSettingGlobals.allowFog, &value)) live.fog = value != 0;
            if (ReadVolatileGlobal(systemSettingGlobals.dynamicDecals, &value)) live.dynamicDecals = value != 0;
            if (ReadVolatileGlobal(systemSettingGlobals.maxActiveDecals, &value)) live.maxActiveDecals = std::clamp(static_cast<int>(value), 0, MostActiveDecals);
            if (ReadVolatileGlobal(systemSettingGlobals.dropShadows, &value)) live.dropShadows = value != 0;
            // As the engine holds a material's quality level: below zero the highest.
            if (ReadVolatileGlobal(systemSettingGlobals.materialQuality, &value)) live.materialQuality = std::clamp(static_cast<int>(value), 0, 2);
            if (ReadVolatileGlobal(systemSettingGlobals.shSecondaryLighting, &value)) live.shSecondaryLighting = value != 0;
            if (ReadVolatileGlobal(systemSettingGlobals.dynamicLights, &value)) live.dynamicLights = value != 0;
            if (ReadVolatileGlobal(systemSettingGlobals.speedTreeWind, &value)) live.speedTreeWind = value != 0;
            if (ReadVolatileGlobal(systemSettingGlobals.bloom, &value)) live.bloom = value != 0;
            TextureGroups groups{};
            if (ReadTextureGroups(systemSettingGlobals.textureGroups, &groups)) live.textureGroups = groups;

            float percentage = 0.0f;
            if (ReadVolatileGlobal(systemSettingGlobals.screenPercentage, &percentage) && std::isfinite(percentage) && percentage >= 25.0f && percentage <= 200.0f) {
                const int mapped = std::clamp(static_cast<int>(std::lround(percentage)), 50, 100);
                live.resolutionScale = fromManager ? (std::min)(live.resolutionScale, mapped) : mapped;
                fromSystem = true;
            }
            return fromSystem;
        }

        // Documents\My Games\<home>\ChaosGame\Config, the home folder as Tempest names it for each instance.
        std::filesystem::path GameConfigFolder() {
            wchar_t documents[MAX_PATH]{};
            if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, documents))) return {};
            std::wstring home = L"Paladins";
            int argumentCount = 0;
            std::unique_ptr<wchar_t*, decltype(&LocalFree)> arguments(CommandLineToArgvW(GetCommandLineW(), &argumentCount), &LocalFree);
            constexpr wchar_t Prefix[] = L"-homedir=";
            for (int index = 1; arguments && index < argumentCount; ++index) {
                const wchar_t* argument = arguments.get()[index];
                if (_wcsnicmp(argument, Prefix, std::size(Prefix) - 1) == 0) home = argument + std::size(Prefix) - 1;
            }
            return std::filesystem::path(documents) / L"My Games" / home / L"ChaosGame" / L"Config";
        }

        // Read again only when the file changed: the game writes it when its options are saved.
        std::optional<LiveGame> SystemSettingsFromIni() {
            static const std::filesystem::path folder = GameConfigFolder();
            if (folder.empty()) return std::nullopt;
            const std::filesystem::path path = folder / L"ChaosSystemSettings.ini";
            WIN32_FILE_ATTRIBUTE_DATA attributes{};
            if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes)) return std::nullopt;
            if (CompareFileTime(&attributes.ftLastWriteTime, &iniReading.written) != 0) {
                iniReading.written = attributes.ftLastWriteTime;
                iniReading.live = ReadSystemSettingsIni(path);
            }
            return iniReading.live;
        }
#endif

    } // namespace

    void SetPreset(Preset preset) {
        const auto clamped = static_cast<std::uint8_t>(preset <= Preset::Custom ? preset : Preset::MatchGame);
        presetValue.store(clamped, std::memory_order_relaxed);
    }

    Preset CurrentPreset() {
        const auto raw = presetValue.load(std::memory_order_relaxed);
        return raw <= static_cast<std::uint8_t>(Preset::Custom) ? static_cast<Preset>(raw) : Preset::MatchGame;
    }

    void SetCustomLevels(const Levels& levels) {
        Levels clamped;
        clamped.renderScalePercent = QuantizedScale(levels.renderScalePercent);
        clamped.antiAliasing = ClampedLevel(MsaaSamples, levels.antiAliasing);
        clamped.shadows = ClampedLevel(ShadowAtlasSizes, levels.shadows);
        clamped.characterModels = ClampedLevel(CharacterLods, levels.characterModels);
        clamped.characterTextures = ClampedLevel(CharacterTextureSizes, levels.characterTextures);
        clamped.mapTextures = ClampedLevel(MapLayerTextureSizes, levels.mapTextures);
        clamped.mapLighting = ClampedLevel(MapLightMapSizes, levels.mapLighting);

        std::scoped_lock lock(stateMutex);
        customLevels = clamped;
    }

    Levels CustomLevels() {
        std::scoped_lock lock(stateMutex);
        return customLevels;
    }

    void SetLiveGame(const LiveGame& live) {
        std::scoped_lock lock(stateMutex);
        liveGame = live;
    }

    std::optional<std::size_t> TextureGroupIndex(std::string_view lowerName) {
        constexpr std::string_view Prefix = "texturegroup_";
        if (!lowerName.starts_with(Prefix)) return std::nullopt;
        lowerName.remove_prefix(Prefix.size());
        for (std::size_t i = 0; i < TextureGroupCount; ++i)
            if (TextureGroupNames[i] == lowerName) return i;
        return std::nullopt;
    }

    std::optional<LiveGame> ReadSystemSettingsIni(const std::filesystem::path& path) {
        std::ifstream file(path);
        if (!file) return std::nullopt;
        LiveGame live;
        TextureGroups groups{};
        std::array<bool, TextureGroupCount> grouped{};
        std::string section;
        std::string line;
        while (std::getline(file, line)) {
            const std::string_view text = Trimmed(line);
            if (text.empty() || text.front() == ';') continue;
            if (text.front() == '[') {
                section = LowerText(text);
                continue;
            }
            if (section != "[systemsettings]") continue;
            const std::size_t equals = text.find('=');
            if (equals == std::string_view::npos) continue;
            const std::string key = LowerText(Trimmed(text.substr(0, equals)));
            const std::string_view value = text.substr(equals + 1);
            if (const auto group = TextureGroupIndex(key)) {
                if (const auto parsed = ParseTextureGroup(value)) {
                    groups[*group] = *parsed;
                    grouped[*group] = true;
                }
            } else if (key == "detailmode") {
                live.detailMode = std::clamp(IniNumber(value), 0, 2);
                live.worldDetail = live.textureDetail = live.detailMode + 1;
            } else if (key == "dynamicshadows") {
                live.shadowDetail = IniFlag(value) ? 2 : 0;
            } else if (key == "maxmultisamples") {
                const int samples = IniNumber(value);
                live.antiAliasing = samples <= 1 ? 0 : samples <= 2 ? 1 : 2;
            } else if (key == "skeletalmeshlodbias") {
                live.skeletalLodBias = std::clamp(IniNumber(value), -4, 8);
            } else if (key == "screenpercentage") {
                live.resolutionScale = std::clamp(IniNumber(value), 50, 100);
            } else if (key == "particlelodbias") {
                live.particleLodBias = std::clamp(IniNumber(value), -16, 64);
            } else if (key == "maxanisotropy") {
                live.maxAnisotropy = std::clamp(IniNumber(value), 0, 64);
            } else if (key == "ballowfog") {
                live.fog = IniFlag(value);
            } else if (key == "dynamicdecals") {
                live.dynamicDecals = IniFlag(value);
            } else if (key == "maxactivedecals") {
                live.maxActiveDecals = std::clamp(IniNumber(value), 0, MostActiveDecals);
            } else if (key == "ballowdropshadows") {
                live.dropShadows = IniFlag(value);
            } else if (key == "materialqualitylevel") {
                live.materialQuality = std::clamp(IniNumber(value), 0, 2);
            } else if (key == "shsecondarylighting") {
                live.shSecondaryLighting = IniFlag(value);
            } else if (key == "dynamiclights") {
                live.dynamicLights = IniFlag(value);
            } else if (key == "speedtreewind") {
                live.speedTreeWind = IniFlag(value);
            } else if (key == "bloom") {
                live.bloom = IniFlag(value);
            }
        }
        // A group the file leaves out keeps the engine's default, which no texture of a match falls under.
        if (std::find(grouped.begin(), grouped.end(), true) != grouped.end()) live.textureGroups = groups;
        live.valid = true;
        return live;
    }

    void PollLiveVideoSettings(std::uint64_t nowMs) {
#ifndef _WIN32
        // No game runs beside the browser's viewer: "match the game" falls back to the medium levels.
        (void)nowMs;
#else
        constexpr std::uint64_t VideoPollIntervalMs = 2000;
        if (lastVideoSettingsPoll && nowMs - lastVideoSettingsPoll < VideoPollIntervalMs) return;
        lastVideoSettingsPoll = nowMs;

        ScanSystemSettingGlobals();
        LiveGame live;
        bool fromManager = false;
        if (const UTgSettingsManager* manager = FindSettingsManager()) fromManager = ReadSettingsManagerVideo(manager, &live);
        const bool fromSystem = ReadSystemSettings(fromManager, live);
        // Without the engine's own values, those the game started with.
        const auto fromIni = !fromSystem || !live.textureGroups ? SystemSettingsFromIni() : std::nullopt;
        if (fromIni && !fromSystem && !fromManager) {
            live = *fromIni;
        } else if (fromIni && !fromSystem) {
            live.skeletalLodBias = fromIni->skeletalLodBias;
            live.detailMode = fromIni->detailMode;
            live.particleLodBias = fromIni->particleLodBias;
            live.maxAnisotropy = fromIni->maxAnisotropy;
            live.fog = fromIni->fog;
            live.dynamicDecals = fromIni->dynamicDecals;
            live.maxActiveDecals = fromIni->maxActiveDecals;
            live.dropShadows = fromIni->dropShadows;
            live.materialQuality = fromIni->materialQuality;
            live.shSecondaryLighting = fromIni->shSecondaryLighting;
            live.dynamicLights = fromIni->dynamicLights;
            live.speedTreeWind = fromIni->speedTreeWind;
            live.bloom = fromIni->bloom;
            live.textureGroups = fromIni->textureGroups;
        } else if (fromIni) {
            live.textureGroups = fromIni->textureGroups;
        }

        live.valid = live.valid || fromManager || fromSystem;
        if (live != lastLiveVideoSettings) {
            lastLiveVideoSettings = live;
            SetLiveGame(live);
        }
#endif
    }

    void SetDrawingClip(bool drawing) {
        drawingClip.store(drawing, std::memory_order_relaxed);
    }

    void SetMostRenderScale(int percent) {
        mostRenderScale.store(percent, std::memory_order_relaxed);
    }

    Levels EffectiveLevels() {
        return Resolve(CurrentPreset(), CustomLevels(), CurrentLiveGame());
    }

    Settings Effective() {
        const Preset preset = CurrentPreset();
        const LiveGame live = CurrentLiveGame();
        Settings settings = SettingsFor(Resolve(preset, CustomLevels(), live));
        if (preset == Preset::MatchGame && live.valid) FollowSystemSettings(live, settings);
        settings.renderScalePercent = (std::min)(settings.renderScalePercent, mostRenderScale.load(std::memory_order_relaxed));
        if (drawingClip.load(std::memory_order_relaxed)) {
            constexpr unsigned SmoothestSamples = 4;
            settings.renderScalePercent = 100;
            settings.msaaSamples = SmoothestSamples;
        }
        return settings;
    }

} // namespace MatchLedger::Quality
