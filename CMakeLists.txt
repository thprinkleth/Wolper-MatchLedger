# The fight view's timing log (MatchLedgerFightProbe.h) is for internal builds only.
set(WOLPER_MATCH_LEDGER_DEFINITIONS)
if(WOLPER_INTERNAL_BUILD)
    set(WOLPER_MATCH_LEDGER_DEFINITIONS WOLPER_MATCH_LEDGER_FIGHT_PROBE=1)
endif()

# The cheat check's rules and its reports live in a private repository checked
# out at cheatcheck/, whose CheatCheck.cmake sets the lists below. Without it,
# placeholders stand in that check no one and send no reports.
set(WOLPER_MATCH_LEDGER_CHEAT_CHECK "${WOLPER_RUNTIME_ROOT}/products/matchledger/cheatcheck/CheatCheck.cmake")
if(EXISTS "${WOLPER_MATCH_LEDGER_CHEAT_CHECK}")
    include("${WOLPER_MATCH_LEDGER_CHEAT_CHECK}")
else()
    set(WOLPER_MATCH_LEDGER_CHEAT_CHECK_INCLUDE_DIRS)
    set(WOLPER_MATCH_LEDGER_CHEAT_CHECK_SOURCES
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerCombatPlaceholder.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerReportsPlaceholder.cpp")
    set(WOLPER_MATCH_LEDGER_CHEAT_CHECK_WEB_SOURCES
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerCombatPlaceholder.cpp")
    set(WOLPER_MATCH_LEDGER_CHEAT_CHECK_CONSTENC)
    set(WOLPER_MATCH_LEDGER_CHEAT_CHECK_FLATTEN)
endif()

# Every Match Ledger source that compiles under the Arkari clang-cl is built
# through the obfuscation toolchain when WOLPER_OBFUSCATE is ON, and as a plain
# MSVC object library otherwise, so shipped mechanism code resists static
# cross-reference and call-graph recovery. This covers the match-snapshot
# combat/aim analysis, the record/format/reconstruct storage and streaming,
# package object reconstruction, the game-file extraction worker,
# play-of-the-game selection, the 3D fight-view render/model/map/effect code,
# the HUD art and font pipeline, the device catalogue, and the cheat check. The
# native remainder stays MSVC below: the objective-map, game-read, runtime,
# settings, sound and product-extension TUs. This manifest names no product to
# the shared build; it opts its own sources into the gate from its own folder.
wolper_add_obfuscated_lib(WolperMatchLedgerSensitive
    INCLUDE_DIRS "${WOLPER_RUNTIME_ROOT}/products/matchledger" "${WOLPER_RUNTIME_ROOT}/products/matchledger/src" ${WOLPER_MATCH_LEDGER_CHEAT_CHECK_INCLUDE_DIRS} "${WOLPER_RUNTIME_ROOT}/ext/xz/src/liblzma/api"
    DEFINITIONS ${WOLPER_MATCH_LEDGER_DEFINITIONS} LZMA_API_STATIC
    SOURCES
        ${WOLPER_MATCH_LEDGER_CHEAT_CHECK_SOURCES}
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerAim.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerArchive.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionMoves.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerClientId.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerDeviceLinks.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerHealSources.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerPackageObjects.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerPellets.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerPlayDirector.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerPlayOfTheGame.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerLiveHttp.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerLiveMatch.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerLiveUpload.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerLiveWatch.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerRecorder.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerShotFlight.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerStorage.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerStreamFile.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerGameFiles.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionModel.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionLook.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightAim.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPayload.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPose.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseActions.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseHands.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseRide.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseSlots.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightView.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewCamera.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewModels.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewShaders.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffects.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectsLoad.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectsSim.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectLook.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectsGpu.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerDecals.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerDecalsLoad.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerDecalsGpu.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapScene.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLook.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookBake.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookShaders.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookGpu.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLight.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapEffects.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerGameShaders.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerMaterialCurves.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerKillcamLayer.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerModel.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerModelStreams.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerCrew.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerGlb.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionAssets.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionAnimTree.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionBodyParts.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionBodyPlays.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionPieces.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionScripts.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionWeapons.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerHudArt.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerMovieArt.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerSwfShapes.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerImage.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerHudFonts.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUi.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiAbilitySquares.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiCheat.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiClipExport.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiCommon.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightDeaths.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightEffects.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightMarks.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightScene.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiGauges.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiHistory.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiKillcam.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiLoadout.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOptions.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOutlines.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOverlays.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOwnActions.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPets.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPlayers.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPlays.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPotg.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiReplay.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiReplayHud.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiRewards.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiSavedData.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiScoreboard.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiScreenEffects.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiStats.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Anticheat/DeviceCatalogue.cpp"
    # Integer and float constant encryption is enabled only for the cold
    # mechanism and detection TUs that carry sensitive numeric constants
    # (detection thresholds, aim magic numbers, record/format sizes) and that
    # the Arkari constant-encryption pass compiles cleanly. It is left off every
    # per-frame/per-poll render, UI, game-thread capture, and live chunk-write TU,
    # and off the three cold TUs whose codegen the pass crashes (ChampionMoves,
    # PackageObjects, ShotFlight), so the obfuscated DLL links and runs fast.
    CONSTENC
        MatchLedgerArchive
        MatchLedgerStorage
        MatchLedgerPlayOfTheGame
        MatchLedgerGameFiles
        MatchLedgerClientId
        DeviceCatalogue
        ${WOLPER_MATCH_LEDGER_CHEAT_CHECK_CONSTENC}
    # Control-flow flattening for the cold record, storage, report and
    # detection TUs, which run on load, seek and record rather than per frame.
    FLATTEN
        MatchLedgerArchive
        MatchLedgerStorage
        MatchLedgerChampionMoves
        MatchLedgerPlayOfTheGame
        MatchLedgerPackageObjects
        MatchLedgerGameFiles
        MatchLedgerClientId
        DeviceCatalogue
        ${WOLPER_MATCH_LEDGER_CHEAT_CHECK_FLATTEN})

wolper_add_product(
    TARGET WolperMatchLedger OUTPUT WolperMatchLedger
    SETTINGS_FILE "match-ledger.json" MENU_ID "WolperMatchLedgerMenu"
    VERSION 5.6.0
    PRODUCT_BIT 14 TAB 15
    PACKAGE WOLPER-MATCH-LEDGER.tempest ALL_IN_ONE PUBLIC
    COMPOSITION_SOURCE "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerProductComposition.cpp"
    EXTRA_SOURCES
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Capture/MatchLedgerFireModes.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Capture/MatchLedgerGameReads.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Capture/MatchLedgerIdleCapture.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Capture/MatchLedgerOwnCapture.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerMapScript.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerObjectiveMap.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerQuality.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerRuntime.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerSettings.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundBanks.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundCapture.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundEngine.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundMixer.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundNames.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundPlayer.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerWwiseBank.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerTitles.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerProductExtension.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerVideoFile.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerVideoFrames.cpp"
    EXTRA_DEFINITIONS ${WOLPER_MATCH_LEDGER_DEFINITIONS}
    EXTRA_INCLUDE_DIRECTORIES "${WOLPER_RUNTIME_ROOT}/products/matchledger" "${WOLPER_RUNTIME_ROOT}/products/matchledger/src"
    EXTRA_LIBRARIES d3dcompiler bcrypt mfplat mfreadwrite mfuuid WolperMatchLedgerSensitive WolperLzma WolperUpkTool)

# The replay viewer in a browser (the web preset). See src/Web.
set(WOLPER_MATCH_LEDGER_WEB_ASSETS
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionBodyPlays.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionModel.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionMoves.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionScripts.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerGameFiles.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerGameShaders.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerMapScript.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerMaterialCurves.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerObjectiveMap.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerPackageObjects.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerHudFonts.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerMovieArt.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerSwfShapes.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerTitles.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerCrew.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerGlb.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Support/MatchLedgerImage.cpp")
# The 3D view and what feeds it, on Direct3D 11 over WebGPU (runtime/src/Web/D3D11). MatchLedgerKillcamLayer hooks
# the game's own frames and has no place here.
set(WOLPER_MATCH_LEDGER_WEB_VIEW
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionAnimTree.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionAssets.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionBodyParts.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionLook.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionPieces.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Assets/MatchLedgerChampionWeapons.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerDecals.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerDecalsGpu.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerDecalsLoad.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectLook.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffects.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectsGpu.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectsLoad.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerEffectsSim.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightAim.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPayload.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPose.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseActions.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseHands.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseRide.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightPoseSlots.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightView.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewCamera.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewModels.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewShaders.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapEffects.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLight.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLook.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookBake.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookGpu.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookShaders.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapScene.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerShotFlight.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Hud/MatchLedgerHudArt.cpp")
set(WOLPER_MATCH_LEDGER_WEB_UI
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Anticheat/DeviceCatalogue.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundBanks.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundEngine.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundMixer.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundNames.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundPlayer.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerWwiseBank.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerKillcamLayerWeb.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerQuality.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerSettings.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerReportsPlaceholder.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUi.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiAbilitySquares.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiCheat.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiCommon.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightDeaths.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightEffects.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightMarks.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiFightScene.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiGauges.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiHistory.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiKillcam.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiLoadout.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOptions.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOutlines.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOverlays.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiOwnActions.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPets.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPlayers.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPlays.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiPotg.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiReplay.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiReplayHud.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiRewards.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiScoreboard.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiScreenEffects.cpp"
    "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Ui/MatchLedgerUiStats.cpp")
wolper_add_web_viewer(
    TARGET WolperMatchLedgerWeb
    OUTPUT matchledger
    READER
    SOURCES
        ${WOLPER_MATCH_LEDGER_WEB_ASSETS}
        ${WOLPER_MATCH_LEDGER_WEB_VIEW}
        ${WOLPER_MATCH_LEDGER_WEB_UI}
        ${WOLPER_MATCH_LEDGER_CHEAT_CHECK_WEB_SOURCES}
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerAim.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerDeviceLinks.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerHealSources.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerModel.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerModelStreams.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerPellets.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerPlayDirector.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Model/MatchLedgerPlayOfTheGame.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Product/MatchLedgerRuntimeWeb.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerArchive.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerLiveMatch.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerStorage.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Storage/MatchLedgerStreamFile.cpp"
        "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Web/MatchLedgerWebMain.cpp"
    INCLUDE_DIRS "${WOLPER_RUNTIME_ROOT}/products/matchledger" "${WOLPER_RUNTIME_ROOT}/products/matchledger/src" ${WOLPER_MATCH_LEDGER_CHEAT_CHECK_INCLUDE_DIRS}
    LIBRARIES WolperLzma
    # The sound mixer runs on the browser's audio thread (Audio/MatchLedgerSoundMixer.cpp).
    LINK_OPTIONS "--js-library=${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundMixer.js" -sAUDIO_WORKLET -sWASM_WORKERS)
if(EMSCRIPTEN)
    set_property(TARGET WolperMatchLedgerWeb APPEND PROPERTY LINK_DEPENDS "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Audio/MatchLedgerSoundMixer.js")
endif()
if(EMSCRIPTEN)
    target_link_libraries(WolperMatchLedgerWeb PRIVATE WolperWebD3D11)
    wolper_web_hlsl_pack(
        TARGET WolperMatchLedgerWeb
        DRIVER_SOURCES
            "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/Web/MatchLedgerShaderBake.cpp"
            "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerFightViewShaders.cpp"
            "${WOLPER_RUNTIME_ROOT}/products/matchledger/src/FightView/MatchLedgerMapLookShaders.cpp"
        INCLUDE_DIRS "${WOLPER_RUNTIME_ROOT}/products/matchledger" "${WOLPER_RUNTIME_ROOT}/products/matchledger/src"
        DEFINITIONS IMGUI_DEFINE_MATH_OPERATORS)
endif()
