#include <string>
#include <utility>
#include "Product/MatchLedgerQuality.h"
#include "Product/MatchLedgerRuntime.h"
#include "Assets/MatchLedgerGameFiles.h"
#include "Audio/MatchLedgerSoundPlayer.h"
#ifdef _WIN32
#include "Storage/MatchLedgerLiveUpload.h"
#endif
#include "Ui/MatchLedgerUi.h"
#include "ext/json.hpp"
#include "src/Settings/Settings.h"

namespace {
    using Json = nlohmann::json;

    const char* QualityName(MatchLedger::Quality::Preset preset) {
        switch (preset) {
            case MatchLedger::Quality::Preset::Low:
                return "low";
            case MatchLedger::Quality::Preset::Medium:
                return "medium";
            case MatchLedger::Quality::Preset::High:
                return "high";
            case MatchLedger::Quality::Preset::Custom:
                return "custom";
            case MatchLedger::Quality::Preset::MatchGame:
            default:
                return "match";
        }
    }

    MatchLedger::Quality::Preset QualityFromName(const std::string& name) {
        if (name == "low") return MatchLedger::Quality::Preset::Low;
        if (name == "medium") return MatchLedger::Quality::Preset::Medium;
        if (name == "high") return MatchLedger::Quality::Preset::High;
        if (name == "custom") return MatchLedger::Quality::Preset::Custom;
        return MatchLedger::Quality::Preset::MatchGame;
    }

    MatchLedger::Quality::Levels QualityLevelsFrom(const Json& json) {
        MatchLedger::Quality::Levels levels;
        levels.renderScalePercent = json.value("resolution", levels.renderScalePercent);
        levels.antiAliasing = json.value("antiAliasing", levels.antiAliasing);
        levels.shadows = json.value("shadows", levels.shadows);
        levels.characterModels = json.value("characterModels", levels.characterModels);
        levels.characterTextures = json.value("characterTextures", levels.characterTextures);
        levels.mapTextures = json.value("mapTextures", levels.mapTextures);
        levels.mapLighting = json.value("mapLighting", levels.mapLighting);
        return levels;
    }

    Json QualityLevelsJson(const MatchLedger::Quality::Levels& levels) {
        return {{"resolution", levels.renderScalePercent}, {"antiAliasing", levels.antiAliasing}, {"shadows", levels.shadows}, {"characterModels", levels.characterModels}, {"characterTextures", levels.characterTextures}, {"mapTextures", levels.mapTextures}, {"mapLighting", levels.mapLighting}};
    }

    MatchLedger::Ui::ClipSettings ClipSettingsFrom(const Json& json) {
        MatchLedger::Ui::ClipSettings settings;
        settings.offered = json.value("offered", settings.offered);
        settings.size = json.value("size", settings.size);
        settings.rate = json.value("rate", settings.rate);
        settings.underLimit = json.value("underLimit", settings.underLimit);
        settings.limit = json.value("limitMiB", settings.limit);
        settings.hud = json.value("hud", settings.hud);
        return settings;
    }

    Json ClipSettingsJson(const MatchLedger::Ui::ClipSettings& settings) {
        return {{"offered", settings.offered}, {"size", settings.size}, {"rate", settings.rate}, {"underLimit", settings.underLimit}, {"limitMiB", settings.limit}, {"hud", settings.hud}};
    }

#ifdef _WIN32
    void LoadLive(const Json& live) {
        MatchLedger::LiveUpload::Settings settings;
        settings.token = live.value("token", settings.token);
        settings.password = live.value("password", settings.password);
        settings.delaySeconds = live.value("delaySeconds", settings.delaySeconds);
        settings.listed = live.value("listed", settings.listed);
        MatchLedger::LiveUpload::Set(std::move(settings));
    }

    Json LiveJson() {
        const auto settings = MatchLedger::LiveUpload::Current();
        return {{"token", settings.token}, {"password", settings.password}, {"delaySeconds", settings.delaySeconds}, {"listed", settings.listed}};
    }
#endif

    void Reset() {
        MatchLedger::Runtime::SetRecording(true);
        MatchLedger::Ui::SetShowDeathRecap(false);
        MatchLedger::Ui::SetShowRoundCard(false);
        MatchLedger::Ui::SetShowRivals(true);
        MatchLedger::Ui::SetShowReport(true);
        MatchLedger::Ui::SetShowKillcam(true);
        MatchLedger::Ui::SetShowPlayOfTheGame(true);
        MatchLedger::Ui::SetShowPlayOfTheRound(true);
        MatchLedger::Ui::SetPlayCamera(0);
        MatchLedger::Ui::SetPlayIntro(1);
        MatchLedger::Ui::SetEnemiesThroughWalls(true);
        MatchLedger::Ui::SetShowRings(false);
        MatchLedger::Ui::SetFreeFieldOfView(120);
        MatchLedger::Ui::SetShowStreaks(true);
        MatchLedger::Ui::SetAsTheySawIt(false);
        MatchLedger::Ui::SetLoadReplaysAhead(true);
        MatchLedger::GameFiles::KeepLoads(true);
        MatchLedger::GameFiles::UseSpare(true);
        MatchLedger::Ui::SetClipExportSettings({});
        MatchLedger::Ui::SetSetupDone(false);
        MatchLedger::Quality::SetPreset(MatchLedger::Quality::Preset::MatchGame);
        MatchLedger::Quality::SetCustomLevels({});
        MatchLedger::SoundPlayer::SetVolume(MatchLedger::SoundPlayer::DefaultVolume);
#ifdef _WIN32
        MatchLedger::LiveUpload::Set({});
#endif
    }

    void Load(const Json& root) {
        try {
            const Json& features = root.at("features");
            if (features.contains("matchLedgerRecording")) MatchLedger::Runtime::SetRecording(features.at("matchLedgerRecording").get<bool>());
            if (features.contains("matchLedgerDeathRecap")) MatchLedger::Ui::SetShowDeathRecap(features.at("matchLedgerDeathRecap").get<bool>());
            if (features.contains("matchLedgerRoundCard")) MatchLedger::Ui::SetShowRoundCard(features.at("matchLedgerRoundCard").get<bool>());
            if (features.contains("matchLedgerRivals")) MatchLedger::Ui::SetShowRivals(features.at("matchLedgerRivals").get<bool>());
            if (features.contains("matchLedgerReport")) MatchLedger::Ui::SetShowReport(features.at("matchLedgerReport").get<bool>());
            if (features.contains("matchLedgerKillcam")) MatchLedger::Ui::SetShowKillcam(features.at("matchLedgerKillcam").get<bool>());
            if (features.contains("matchLedgerPlayOfTheGame")) MatchLedger::Ui::SetShowPlayOfTheGame(features.at("matchLedgerPlayOfTheGame").get<bool>());
            if (features.contains("matchLedgerPlayOfTheRound")) MatchLedger::Ui::SetShowPlayOfTheRound(features.at("matchLedgerPlayOfTheRound").get<bool>());
            // Saved as on or off before Balanced and Random were added.
            if (features.contains("matchLedgerDirectPlays") && features.at("matchLedgerDirectPlays").is_boolean()) MatchLedger::Ui::SetPlayCamera(features.at("matchLedgerDirectPlays").get<bool>() ? 2 : 0);
            if (features.contains("matchLedgerPlayCamera") && features.at("matchLedgerPlayCamera").is_number_integer()) MatchLedger::Ui::SetPlayCamera(features.at("matchLedgerPlayCamera").get<int>());
            // Saved as on or off before Random was added.
            if (features.contains("matchLedgerRewindIntro") && features.at("matchLedgerRewindIntro").is_boolean()) MatchLedger::Ui::SetPlayIntro(features.at("matchLedgerRewindIntro").get<bool>() ? 1 : 0);
            if (features.contains("matchLedgerPlayIntro") && features.at("matchLedgerPlayIntro").is_number_integer()) MatchLedger::Ui::SetPlayIntro(features.at("matchLedgerPlayIntro").get<int>());
            if (features.contains("matchLedgerEnemiesThroughWalls")) MatchLedger::Ui::SetEnemiesThroughWalls(features.at("matchLedgerEnemiesThroughWalls").get<bool>());
            if (features.contains("matchLedgerCirclesUnderPlayers")) MatchLedger::Ui::SetShowRings(features.at("matchLedgerCirclesUnderPlayers").get<bool>());
            if (features.contains("matchLedgerFreeCameraFov")) MatchLedger::Ui::SetFreeFieldOfView(features.at("matchLedgerFreeCameraFov").get<float>());
            if (features.contains("matchLedgerKillStreaks")) MatchLedger::Ui::SetShowStreaks(features.at("matchLedgerKillStreaks").get<bool>());
            if (features.contains("matchLedgerAsTheySawIt")) MatchLedger::Ui::SetAsTheySawIt(features.at("matchLedgerAsTheySawIt").get<bool>());
            if (features.contains("matchLedgerLoadReplaysAhead")) MatchLedger::Ui::SetLoadReplaysAhead(features.at("matchLedgerLoadReplaysAhead").get<bool>());
            if (features.contains("matchLedgerKeepLoads")) MatchLedger::GameFiles::KeepLoads(features.at("matchLedgerKeepLoads").get<bool>());
            if (features.contains("matchLedgerUseSpare")) MatchLedger::GameFiles::UseSpare(features.at("matchLedgerUseSpare").get<bool>());
            if (features.contains("matchLedgerClipExport") && features.at("matchLedgerClipExport").is_object()) MatchLedger::Ui::SetClipExportSettings(ClipSettingsFrom(features.at("matchLedgerClipExport")));
            if (features.contains("matchLedgerSetupDone")) MatchLedger::Ui::SetSetupDone(features.at("matchLedgerSetupDone").get<bool>());
            if (features.contains("matchLedgerViewQuality") && features.at("matchLedgerViewQuality").is_string()) MatchLedger::Quality::SetPreset(QualityFromName(features.at("matchLedgerViewQuality").get<std::string>()));
            if (features.contains("matchLedgerViewQualityLevels") && features.at("matchLedgerViewQualityLevels").is_object()) MatchLedger::Quality::SetCustomLevels(QualityLevelsFrom(features.at("matchLedgerViewQualityLevels")));
            if (features.contains("matchLedgerSoundVolume")) MatchLedger::SoundPlayer::SetVolume(features.at("matchLedgerSoundVolume").get<float>());
#ifdef _WIN32
            if (features.contains("matchLedgerLive") && features.at("matchLedgerLive").is_object()) LoadLive(features.at("matchLedgerLive"));
#endif
        } catch (...) {
        }
    }

    void Save(Json&, Json& features, Json&) {
        features["matchLedgerRecording"] = MatchLedger::Runtime::Recording();
        features["matchLedgerDeathRecap"] = MatchLedger::Ui::ShowDeathRecap();
        features["matchLedgerRoundCard"] = MatchLedger::Ui::ShowRoundCard();
        features["matchLedgerRivals"] = MatchLedger::Ui::ShowRivals();
        features["matchLedgerReport"] = MatchLedger::Ui::ShowReport();
        features["matchLedgerKillcam"] = MatchLedger::Ui::ShowKillcam();
        features["matchLedgerPlayOfTheGame"] = MatchLedger::Ui::ShowPlayOfTheGame();
        features["matchLedgerPlayOfTheRound"] = MatchLedger::Ui::ShowPlayOfTheRound();
        features["matchLedgerPlayCamera"] = MatchLedger::Ui::PlayCamera();
        features["matchLedgerPlayIntro"] = MatchLedger::Ui::PlayIntro();
        features["matchLedgerEnemiesThroughWalls"] = MatchLedger::Ui::EnemiesThroughWalls();
        features["matchLedgerCirclesUnderPlayers"] = MatchLedger::Ui::ShowRings();
        features["matchLedgerFreeCameraFov"] = MatchLedger::Ui::FreeFieldOfView();
        features["matchLedgerKillStreaks"] = MatchLedger::Ui::ShowStreaks();
        features["matchLedgerAsTheySawIt"] = MatchLedger::Ui::AsTheySawIt();
        features["matchLedgerLoadReplaysAhead"] = MatchLedger::Ui::LoadReplaysAhead();
        features["matchLedgerKeepLoads"] = MatchLedger::GameFiles::KeepsLoads();
        features["matchLedgerUseSpare"] = MatchLedger::GameFiles::UsesSpare();
        features["matchLedgerClipExport"] = ClipSettingsJson(MatchLedger::Ui::ClipExportSettings());
        features["matchLedgerSetupDone"] = MatchLedger::Ui::SetupDone();
        features["matchLedgerViewQuality"] = QualityName(MatchLedger::Quality::CurrentPreset());
        features["matchLedgerViewQualityLevels"] = QualityLevelsJson(MatchLedger::Quality::CustomLevels());
        features["matchLedgerSoundVolume"] = MatchLedger::SoundPlayer::Volume();
#ifdef _WIN32
        features["matchLedgerLive"] = LiveJson();
#endif
    }
} // namespace

namespace MatchLedger {
    void RegisterSettings() {
        ::Settings::RegisterProduct({Reset, Load, Save});
    }
} // namespace MatchLedger
