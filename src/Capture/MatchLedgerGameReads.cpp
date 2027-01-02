#include "Capture/MatchLedgerGameReads.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
#include "Support/MatchLedgerMath.h"
#include "Support/MatchLedgerReadAhead.h"

namespace MatchLedger::GameReads {
    namespace {

        ClassName effectManagerClass{"TgEffectManager"};
        ClassName deployableInfoClass{"TgRepInfo_Deployable"};
        ClassName deployableClass{"TgDeployable"};
        ClassName capturePointClass{"TgChaosCapturePoint"};
        ClassName controllerClass{"TgPlayerController"};
        ClassName bombBagClass{"TgDeploy_BombQueenBombBag"};
        ClassName effectSpotsClass{"TgDeploy_EffectSpots"};

        // Io's Luna is a character pawn of its own (TgPawn_DruidGuardian), not a TgPawn_Pet.
        ClassName petClass{"TgPawn_Pet"};
        ClassName guardianClass{"TgPawn_DruidGuardian"};
        ClassName illusionPawnClass{"TgPawn_Illusion"};
        ClassName etherealClass{"TgPawn_KasumiEthereal"};

        struct ChampionClass {
            ClassName name;
            ChampionReads reads;
        };

        std::array<ChampionClass, 15> championClasses = {{
            {{"TgPawn_Owl"}, {MeterKind::Strix}},
            {{"TgPawn_Koga"}, {MeterKind::Koga}},
            {{"TgPawn_Imani"}, {MeterKind::Imani}},
            {{"TgPawn_ImaniAvatar"}, {MeterKind::Imani, ChampionMarks::None, true}},
            {{"TgPawn_Corrupter"}, {MeterKind::Vora}},
            {{"TgPawn_Caspian"}, {MeterKind::Caspian}},
            {{"TgPawn_Azaan"}, {MeterKind::Azaan}},
            {{"TgPawn_Furia"}, {MeterKind::Furia}},
            {{"TgPawn_Raum"}, {MeterKind::Raum}},
            {{"TgPawn_Vanguard"}, {MeterKind::Khan}},
            {{"TgPawn_Tiberius"}, {MeterKind::Tiberius}},
            {{"TgPawn_Omen"}, {MeterKind::None, ChampionMarks::Omen}},
            {{"TgPawn_Vampire"}, {MeterKind::None, ChampionMarks::Lillith}},
            {{"TgPawn_Lex"}, {MeterKind::None, ChampionMarks::Lex}},
            {{"TgPawn_Oracle"}, {MeterKind::None, ChampionMarks::Seris}},
        }};

        // Copies up to room pointers from a TArray; negative if the array is unreadable or out of bounds.
        template<class T>
        int ReadPointers(const TArray<T*>& array, const T** pointers, int room) noexcept {
            constexpr int MostAnArrayHolds = 4096;
            __try {
                ArrayView<T*> view{};
                std::memcpy(&view, &array, sizeof(view));
                if (view.count < 0 || view.count > MostAnArrayHolds || view.capacity < view.count || (view.count && !view.data)) return -1;
                const int taken = view.count < room ? view.count : room;
                if (taken) std::memcpy(pointers, view.data, static_cast<std::size_t>(taken) * sizeof(T*));
                return taken;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return -1;
            }
        }

        // SDK offset invariants for direct memory reads below.
        static_assert(offsetof(APawn, Health) == 0x3C4);
        static_assert(offsetof(ATgPawn, r_CurrentPropValues) == 0x810 && offsetof(ATgPawn, r_fCachedMaxHealth) == 0x11A0);
        static_assert(static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SHIELD) == 39 && static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SHIELD_MAX) == 40 && static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SOUL_ARMOR) == 147);
        static_assert(std::extent_v<decltype(ATgPawn::r_CurrentPropValues)> == 153);
        static_assert(static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_MANA_MAX) == 21 && static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_MANA) == 22);
        static_assert(offsetof(ATgPawn, r_ObscuringDeployables) == 0x22B8 && offsetof(ATgDeployable, r_DRI) == 0x440);
        static_assert(offsetof(ATgPawn, r_eGrabState) == 0x5F6 && offsetof(ATgPawn, r_eChargeState) == 0x5F8 && offsetof(ATgPawn, r_eIsStealthed) == 0x643 && offsetof(ATgPawn, r_eCurrentStunType) == 0x64B && offsetof(ATgPawn, r_eMountState) == 0x652);
        static_assert(static_cast<int>(EGrabState::GRAB_None) == 0 && static_cast<int>(EChargeState::CHARGE_None) == 0);
        static_assert(offsetof(ATgPawn, r_nFlashEvent) == 0x19A4 && offsetof(ATgPawn, r_vFlashRefireTime) == 0x1D24 && offsetof(ATgPawn, r_pFlashTarget) == 0x1DA4 && offsetof(ATgPawn, r_nFlashFireInfo) == 0x1FA4 && offsetof(ATgPawn, r_fFireMultiMaxRange) == 0x2024);
        static_assert(offsetof(ATgPawn_Character, r_nCriticalHit) == 0x309C && offsetof(ATgPawn_Character, r_nInHandMaxAmmo) == 0x31A8);
        static_assert(offsetof(ATgPawn_Character, r_nEquippedEmotes) == 0x31B8 && std::extent_v<decltype(ATgPawn_Character::r_nEquippedEmotes)> == EmoteSlots && sizeof(ATgPawn_Character::r_nEquippedEmotes) == sizeof(PawnReading::emotes));
        static_assert(offsetof(ATgRepInfo_Player, r_nMaxArmor) == 0x4BC && offsetof(ATgRepInfo_Player, r_fReviveSecs) == 0x4EC && offsetof(ATgRepInfo_Player, r_nSurrenderVote) == 0x4F8 && offsetof(ATgRepInfo_Player, r_bVisibleOnMap) == 0x4F9 && offsetof(ATgRepInfo_Player, r_nVisibilityMask) == 0x4FC);
        static_assert(offsetof(ATgRepInfo_Player, r_PlayerDeviceAmmo) == 0xE34 && offsetof(ATgRepInfo_Player, r_nKillstreak) == 0x102C && offsetof(ATgRepInfo_Player, r_fUltReadyInSecs) == 0x10CC && offsetof(ATgRepInfo_Player, r_nUltimateCharge) == 0x10D0 && offsetof(ATgRepInfo_Player, r_nRequiredUltimateCharge) == 0x10D4);
        static_assert(offsetof(ATgPawn, m_rVisualRecoil) == 0x2CF4 && offsetof(ATgPawn, m_fVisualRecoilApplicationTime) == 0x2D00 && offsetof(ATgPawn, m_fVisualRecoilDuration) == 0x2D04 && offsetof(ATgPawn, m_VisualRecoilApplied) == 0x2D08);
        static_assert(offsetof(ATgPawn, m_TargetNetReceiveRotation) == 0x2734 && offsetof(ATgPawn, m_nNetRotationCount) == 0x2744 && offsetof(ATgPawn, m_UnpackedRemoteViewPitch) == 0x2764 && offsetof(ATgPawn, r_nFlashQueIndex) == 0x19A0);
        static_assert(sizeof(FRawDistributionFloat) == 0x24 && offsetof(UTgGameplayCurvesSet_GetDistributionValue_Params, T) == 0x24);
        static_assert(offsetof(ATgPawn, r_nPackedFireMultiRanges) == 0x62E && sizeof(ATgPawn::r_nPackedFireMultiRanges) == MostPellets && offsetof(ATgPawn, r_nFireMultiSeed) == 0x2028 && offsetof(ATgPawn, r_fFireMultiSpreadAngle) == 0x202C);
        static_assert(offsetof(ATgPawn, r_EffectManager) == 0x7F8 && offsetof(ATgEffectManager, r_ManagedEffectList) == 0x290);
        static_assert(std::extent_v<decltype(ATgEffectManager::r_ManagedEffectList)> == EffectSlots && sizeof(FEffectListEntry) == sizeof(EffectEntry));
        static_assert(offsetof(FEffectListEntry, nEffectGroupID) == offsetof(EffectEntry, group) && offsetof(FEffectListEntry, byNumStacks) == offsetof(EffectEntry, stacks) && offsetof(FEffectListEntry, fInitTimeRemaining) == offsetof(EffectEntry, timeRemaining) && offsetof(FEffectListEntry, nExtraInfo) == offsetof(EffectEntry, extra));
        static_assert(offsetof(ATgPawn, r_nInCombatNonce) == 0x645 && offsetof(ATgPawn, r_markedByArray) == 0x653 && offsetof(ATgPawn, r_VisibleThroughWallsInstigators) == 0x2358 && offsetof(ATgPawn, r_VisibleThroughStealthInstigators) == 0x23B8 && offsetof(ATgPawn, r_fInCombatTime) == 0x25F8 && offsetof(ATgPawn, r_fLastReplicatedInhandAccuracy) == 0x2BE8);
        static_assert(std::extent_v<decltype(ATgPawn::r_markedByArray)> == 13 && std::extent_v<decltype(ATgPawn::r_VisibleThroughWallsInstigators)> == 12 && std::extent_v<decltype(ATgPawn::r_VisibleThroughStealthInstigators)> == 12);
        static_assert(offsetof(ATgPawn_Character, r_fZoomAmt) == 0x3098);
        static_assert(static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_STEALTH_SOFT_REVEAL_DISTANCE) == 6 && static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_VISIBLE_THROUGH_STEALTH) == 29 && static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SEE_THROUGH_STEALTH) == 32);
        static_assert(offsetof(ATgRepInfo_Player, r_MarkedTargets) == 0xFC0 && std::extent_v<decltype(ATgRepInfo_Player::r_MarkedTargets)> == 5 && sizeof(FMarkedTargetInfo) == 8);
        static_assert(offsetof(ATgPawn_Owl, r_fRemoteOwlStealthJuice) == 0x3368 && offsetof(ATgPawn_Owl, m_fOwlStealthJuice) == 0x3360 && offsetof(ATgPawn_Koga, r_fRemoteStamina) == 0x3374 && offsetof(ATgPawn_Koga, m_fStamina) == 0x3360 && offsetof(ATgPawn_Corrupter, r_nCorruptionStacks) == 0x337C);
        static_assert(offsetof(ATgPawn_Imani, r_eSummoningState) == 0x3360 && offsetof(ATgPawn_Imani, r_fDragonTimePercentRemaining) == 0x3404 && offsetof(ATgPawn_ImaniAvatar, r_CachedImani) == 0x3354);
        static_assert(offsetof(ATgPawn_Caspian, r_nCurrentInhandStacks) == 0x3394 && offsetof(ATgPawn_Azaan, r_fIreBuff) == 0x3354 && offsetof(ATgPawn_Furia, r_fHolyWrathBuff) == 0x3360 && offsetof(ATgPawn_Raum, r_nCurrentShardStacks) == 0x3638 && offsetof(ATgPawn_Raum, r_fSpinUpPct) == 0x3558);
        static_assert(offsetof(ATgPawn_Tiberius, m_CachedUlt) == 0x3364 && offsetof(ATgPawn_Tiberius, r_fRemoteUltDurationPercent) == 0x33B0 && offsetof(ATgPawn_Tiberius, r_nRemainingUltCharges) == 0x33B4 && offsetof(ATgPawn_Tiberius, r_nMaxUltCharges) == 0x33B8);
        static_assert(offsetof(AActor, Timers) == 0xD4 && sizeof(FTimerData) == 0x20 && offsetof(FTimerData, FuncName) == 4 && offsetof(FTimerData, Rate) == 0xC && offsetof(FTimerData, Count) == 0x10);
        static_assert(offsetof(ATgPawn_Omen, r_nMarkedPawnIds) == 0x3354 && std::extent_v<decltype(ATgPawn_Omen::r_nMarkedPawnIds)> == 5 && offsetof(ATgPawn_Vampire, r_nMarkedPawnIds) == 0x3374 && std::extent_v<decltype(ATgPawn_Vampire::r_nMarkedPawnIds)> == 2);
        static_assert(offsetof(ATgPawn_Lex, r_TargetsPlayerInfo) == 0x3388 && offsetof(ATgPawn_Lex, r_TargetStates) == 0x33B0 && std::extent_v<decltype(ATgPawn_Lex::r_TargetStates)> == 5 && std::extent_v<decltype(ATgPawn_Lex::r_TargetsPlayerInfo)> == 5);
        static_assert(offsetof(ATgPawn_Oracle, r_SoulStackTargetPawnId) == 0x33AC && offsetof(ATgPawn_Oracle, r_SoulStackTargetCount) == 0x33D4 && std::extent_v<decltype(ATgPawn_Oracle::r_SoulStackTargetPawnId)> == 10 && std::extent_v<decltype(ATgPawn_Oracle::r_SoulStackTargetCount)> == 10);
        static_assert(offsetof(APlayerReplicationInfo, Ping) == 0x288);
        static_assert(offsetof(ATgRepInfo_Player, r_eCurrentGameModeInstruction) == 0x502 && offsetof(ATgRepInfo_Player, r_PlayerDevices) == 0x68C && sizeof(FDeviceTeamInfo) == 0x28 && std::extent_v<decltype(ATgRepInfo_Player::r_PlayerDevices)> == 49);
        static_assert(offsetof(FDeviceTeamInfo, Level) == 4 && offsetof(FDeviceTeamInfo, CurrentDeviceId) == 8);
        static_assert(offsetof(ATgRepInfo_Player, r_TempItems) == 0xEFC && sizeof(FTempItemInfo) == 0xC && std::extent_v<decltype(ATgRepInfo_Player::r_TempItems)> == 4);
        static_assert(offsetof(ATgRepInfo_Player, r_nCredits) == 0xFF0 && offsetof(ATgRepInfo_Player, r_nEarnedCredits) == 0xFF4 && offsetof(ATgRepInfo_Player, r_nTempCreditsSpent) == 0xFF8 && offsetof(ATgRepInfo_Player, r_nXp) == 0xFFC && offsetof(ATgRepInfo_Player, r_nLevel) == 0x1000 && offsetof(ATgRepInfo_Player, r_nPlayerScore) == 0x1004);
        static_assert(offsetof(ATgRepInfo_Player, r_PingInfo) == 0x104C && sizeof(FsPingInfo) == 0x1C && std::extent_v<decltype(ATgRepInfo_Player::r_PingInfo)> == PingSlots && offsetof(ATgRepInfo_Player, r_vWaypoint) == 0x1704);
        static_assert(offsetof(FsPingInfo, fStartTime) == 4 && offsetof(FsPingInfo, vPingedLoc) == 8 && offsetof(FsPingInfo, eType) == 0x18);
        static_assert(static_cast<int>(ETG_EQUIP_POINT::EQP_AUTO) == 1 && static_cast<int>(ETG_EQUIP_POINT::EQP_OFFHAND) == 2 && static_cast<int>(ETG_EQUIP_POINT::EQP_OFFHAND01) == 3 && static_cast<int>(ETG_EQUIP_POINT::EQP_OFFHAND02) == 4 && static_cast<int>(ETG_EQUIP_POINT::EQP_ALT_FIRE) == 16);
        static_assert(static_cast<int>(ETG_EQUIP_POINT::EQP_CARD) == 5 && static_cast<int>(ETG_EQUIP_POINT::EQP_CARD01) == 19 && static_cast<int>(ETG_EQUIP_POINT::EQP_CARD02) == 20 && static_cast<int>(ETG_EQUIP_POINT::EQP_CARD03) == 21 && static_cast<int>(ETG_EQUIP_POINT::EQP_CARD04) == 22 && static_cast<int>(ETG_EQUIP_POINT::EQP_TALENT) == 26);
        static_assert(offsetof(ATgRepInfo_Game, r_GameType) == 0x308 && offsetof(ATgRepInfo_Game, r_nMissionTimerState) == 0x30B && offsetof(ATgRepInfo_Game, r_eGameTimerState) == 0x30C && offsetof(ATgRepInfo_Game, r_nRoundLimitTimerState) == 0x30D && offsetof(ATgRepInfo_Game, r_nSecondaryTimerState) == 0x30E && offsetof(ATgRepInfo_Game, r_nLastRoundAttacker) == 0x30F &&
                      offsetof(ATgRepInfo_Game, r_nLastRoundWinner) == 0x310 && offsetof(ATgRepInfo_Game, r_GameMode) == 0x315);
        static_assert(offsetof(ATgRepInfo_Game, r_fMissionRemainingTime) == 0x32C && offsetof(ATgRepInfo_Game, r_fMissionTime) == 0x334 && offsetof(ATgRepInfo_Game, c_fMissionTimeSeconds) == 0x33C && offsetof(ATgRepInfo_Game, r_fRoundLimitElapsed) == 0x344 && offsetof(ATgRepInfo_Game, r_fRoundLimitDuration) == 0x348 && offsetof(ATgRepInfo_Game, r_fSecondaryRemainingTime) == 0x34C &&
                      offsetof(ATgRepInfo_Game, r_fSecondaryTime) == 0x354 && offsetof(ATgRepInfo_Game, c_fSecondaryMissionTimeSeconds) == 0x35C);
        static_assert(offsetof(ATgRepInfo_Game, r_fCapturePointOvertimeStartDuration) == 0x360 && offsetof(ATgRepInfo_Game, r_nCapturePointOvertimeStateChange) == 0x364 && offsetof(ATgRepInfo_Game, r_fPayloadOvertimeStartDuration) == 0x368 && offsetof(ATgRepInfo_Game, r_nPayloadOvertimeStateChange) == 0x36C && offsetof(ATgRepInfo_Game, r_fTF1PayloadPushDistance) == 0x370);
        static_assert(offsetof(ATgRepInfo_Game, r_AttackingTaskForce) == 0x3B8 && offsetof(ATgRepInfo_Game, r_CapturingTaskForce) == 0x3C0 && offsetof(ATgRepInfo_Game, r_nChaosRemainingAttackDefendTime) == 0x3C8 && offsetof(ATgRepInfo_Game, r_nPlayOfTheGamePawnId) == 0x3E8 && offsetof(ATgRepInfo_Game, r_nPlayOfTheGameMapLane) == 0x3EC && offsetof(ATgRepInfo_Game, r_fPlayOfTheGameTimeStamp) == 0x400);
        static_assert(offsetof(ATgRepInfo_Game, m_DRIArray) == 0x43C && offsetof(ATgRepInfo_Game, m_CapturePoints) == 0x45C && offsetof(ATgRepInfo_Game, r_nCurrentCheckpoint) == 0x494 && offsetof(ATgRepInfo_Game, r_fPayloadProgressPercent) == 0x4D4 && offsetof(ATgRepInfo_Game, r_fCheckpoint1Percent) == 0x4D8 && offsetof(ATgRepInfo_Game, r_fCheckpoint2Percent) == 0x4DC);
        static_assert(offsetof(ATgRepInfo_Game, r_nPersistentTextID) == 0x530 && offsetof(ATgRepInfo_Game, r_nAlertTextID) == 0x534 && offsetof(ATgRepInfo_Game, r_nAlertIncrement) == 0x538 && offsetof(ATgRepInfo_Game, r_nRemainingObjectiveTime) == 0x53C && offsetof(ATgRepInfo_Game, r_nTotalObjectiveTime) == 0x540);
        static_assert(offsetof(ATeamInfo, TeamIndex) == 0x298 && offsetof(ATgRepInfo_TaskForce, r_nScore) == 0x32C && offsetof(ATgRepInfo_TaskForce, r_fTickets) == 0x330 && offsetof(ATgRepInfo_TaskForce, r_nPhaseTickets) == 0x334 && offsetof(ATgRepInfo_TaskForce, r_fSecondaryScore) == 0x338 && offsetof(ATgRepInfo_TaskForce, r_nScorePercent) == 0x33C);
        static_assert(offsetof(ATgObjective, r_nControllingTaskForceIndex) == 0x281 && offsetof(ATgObjective, r_nContestingTaskForceIndex) == 0x282 && offsetof(ATgObjective, r_eStatus) == 0x283 && offsetof(ATgObjective, r_nControllingTaskForceCount) == 0x284 && offsetof(ATgChaosCapturePoint, r_fCapturedPct) == 0x350);
        static_assert(static_cast<int>(EMissionTimerState::MTS_RUNNING) == 1);
        static_assert(offsetof(AActor, Location) == 0x80);
        static_assert(offsetof(ATgRepInfo_Deployable, r_nHealthCurrent) == 0x280 && offsetof(ATgRepInfo_Deployable, r_nHealthMaximum) == 0x284 && offsetof(ATgRepInfo_Deployable, r_nDeployableId) == 0x28C && offsetof(ATgRepInfo_Deployable, r_nUniqueDeployableId) == 0x290 && offsetof(ATgRepInfo_Deployable, r_fLifespanInitial) == 0x294 && offsetof(ATgRepInfo_Deployable, r_fLifespanSync) == 0x298);
        static_assert(offsetof(ATgRepInfo_Deployable, r_DeployableOwner) == 0x29C && offsetof(ATgRepInfo_Deployable, r_InstigatorInfo) == 0x2A4 && offsetof(ATgRepInfo_Deployable, r_TaskforceInfo) == 0x2AC && offsetof(ATgRepInfo_Deployable, r_ApproxLocation) == 0x2B8 && offsetof(ATgRepInfo_Deployable, r_bVisibleOnMap) == 0x2C8 && offsetof(ATgRepInfo_Deployable, r_eDeployableOverlayIcon) == 0x2CB &&
                      offsetof(ATgRepInfo_Deployable, r_eDeployableOverlayState) == 0x2CC);
        static_assert(offsetof(UPrimitiveComponent, LocalToWorld) == 0xD0 && offsetof(AActor, CreationTime) == 0x12C && offsetof(AActor, Rotation) == 0x8C);
        static_assert(offsetof(ATgDeployable, c_Mesh) == 0x30C && offsetof(ATgDeployable, r_fTimeToDeploySecs) == 0x37C);
        static_assert(offsetof(ATgDeploy_BombQueenBombBag, m_vDeployLocations) == 0x48C && offsetof(ATgDeploy_BombQueenBombBag, m_vSpawnFocusOffset) == 0x4A0 && offsetof(ATgDeploy_BombQueenBombBag, m_fBombInitVelocity) == 0x4C0);
        static_assert(offsetof(ATgDeploy_EffectSpots, r_EffectSpots) == 0x474 && sizeof(FEffectSpotInfo) == 0x2C && offsetof(FEffectSpotInfo, vLocation) == 4 && offsetof(FEffectSpotInfo, fRadius) == 0x1C && offsetof(FEffectSpotInfo, nIntensityLevel) == 0x28);
        static_assert(offsetof(AActor, WorldInfo) == 0x120 && offsetof(AWorldInfo, PawnList) == 0x5B4 && offsetof(APawn, NextPawn) == 0x2AC && offsetof(APawn, Mesh) == 0x48C && offsetof(APawn, HealthMax) == 0x3C8);
        static_assert(offsetof(ATgPawn, r_Owner) == 0x257C && offsetof(ATgPawn, r_nProfileId) == 0x2820 && offsetof(ATgPawn, r_nSkinId) == 0x2828 && offsetof(ATgPawn, r_CloneParentPRI) == 0x29C0 && offsetof(ATgPawn, r_nPawnId) == 0x7D8);
        static_assert(offsetof(ATgPlayerController, r_nFlashProjectile) == 0xAF8 && offsetof(ATgPlayerController, r_FlashProjectileEx) == 0xB78 && offsetof(ATgPlayerController, r_nFirstValidProjIdx) == 0x1378 && offsetof(ATgPlayerController, r_nFlashSimProjIdx) == 0x137C);
        static_assert(std::extent_v<decltype(ATgPlayerController::r_nFlashProjectile)> == RingSize && std::extent_v<decltype(ATgPlayerController::r_FlashProjectileEx)> == RingSize && sizeof(FsSimProjectileFireInfo) == 0x40);
        static_assert(offsetof(FsSimProjectileFireInfo, vLocation) == 4 && offsetof(FsSimProjectileFireInfo, vVelocity) == 0x10 && offsetof(FsSimProjectileFireInfo, vDirectionMunged) == 0x1C && offsetof(FsSimProjectileFireInfo, nActorID) == 0x28 && offsetof(FsSimProjectileFireInfo, nClientFireRequestId) == 0x2C && offsetof(FsSimProjectileFireInfo, ActorType) == 0x30 &&
                      offsetof(FsSimProjectileFireInfo, fGeneric1) == 0x34 && offsetof(FsSimProjectileFireInfo, fTimeDilation) == 0x3C);

        // The SDK pads UTgGameplayCurvesSet_RecoilVisual members 4 bytes past the game's layout.
        constexpr std::size_t RecoilApplicationCurveOffset = 0xD0;

        bool ReadEffectManager(const ATgPawn* pawn, const ATgEffectManager** manager) noexcept {
            __try {
                *manager = pawn->r_EffectManager;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool CopyEffects(const ATgEffectManager* manager, int objectIndex, EffectList& list) noexcept {
            __try {
                if (manager->ObjectInternalInteger != objectIndex) return false;
                std::memcpy(list.data(), manager->r_ManagedEffectList, sizeof(list));
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadEffects(const ATgPawn* pawn, KnownObject& known, EffectList& list) {
            const ATgEffectManager* manager = nullptr;
            if (!ReadEffectManager(pawn, &manager)) return false;
            if (!manager) {
                known = {};
                list = {};
                return true;
            }
            if (!Know(known, manager, effectManagerClass)) return false;
            if (CopyEffects(manager, known.index, list)) return true;
            known = {};
            return false;
        }

        // Walks class chains once per candidate, so only call when a player's pawn changes.
        ChampionReads ChampionReadsOf(const ATgPawn* pawn) {
            for (auto& candidate : championClasses) {
                if (OfClass(pawn, candidate.name)) return candidate.reads;
            }
            return {};
        }

        struct RawStatus {
            MeterRecord meters{};
            SightRecord sight{};
            std::uint8_t markedBy[13]{};
            bool byDruid = false;
            const void* walls[12]{};
            const void* stealth[12]{};
            FMarkedTargetInfo marked[5]{};
            int championPawns[10]{};
            int championCounts[10]{};
            const void* championInfos[5]{};
        };

        // TgPawn_Tiberius.GetRemainingUltPercent, which goes by a timer of the ultimate where the game has the device itself.
        float UltimateLeft(const ATgPawn_Tiberius* pawn, bool local) noexcept {
            constexpr int MostTimers = 64;
            __try {
                if (!local) return pawn->r_fRemoteUltDurationPercent;
                if (!pawn->m_CachedUlt) return 0;
                ArrayView<FTimerData> timers{};
                std::memcpy(&timers, &pawn->m_CachedUlt->Timers, sizeof(timers));
                for (int i = 0; i < timers.count && i < MostTimers; ++i) {
                    const FTimerData& timer = timers.data[i];
                    char name[32];
                    if (timer.Rate > 0 && ReadName(timer.FuncName.Index, name, sizeof(name)) && !std::strcmp(name, "FirePostHitDelay")) return std::clamp(1 - timer.Count / timer.Rate, 0.0f, 1.0f);
                }
                return 0;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return 0;
            }
        }

        bool ReadStatus(const ATgPawn_Character* pawn, const ATgRepInfo_Player* info, ChampionReads champion, bool local, RawStatus& raw) noexcept {
            __try {
                raw.meters.zoom = pawn->r_fZoomAmt;
                raw.meters.accuracy = pawn->r_fLastReplicatedInhandAccuracy;
                raw.meters.combatTime = pawn->r_fInCombatTime;
                raw.meters.nonce = pawn->r_nInCombatNonce;
                raw.meters.kind = static_cast<std::uint8_t>(champion.meter);

                std::memcpy(raw.markedBy, pawn->r_markedByArray, sizeof(raw.markedBy));
                raw.byDruid = pawn->r_bIsMarkedByDruid;
                std::memcpy(raw.walls, pawn->r_VisibleThroughWallsInstigators, sizeof(raw.walls));
                std::memcpy(raw.stealth, pawn->r_VisibleThroughStealthInstigators, sizeof(raw.stealth));
                std::memcpy(raw.marked, info->r_MarkedTargets, sizeof(raw.marked));

                const float* properties = pawn->r_CurrentPropValues;
                raw.sight.softRevealFeet = properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_STEALTH_SOFT_REVEAL_DISTANCE)];
                if (properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_VISIBLE_THROUGH_STEALTH)] > 0) raw.sight.flags |= SightVisibleThroughStealth;
                if (properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SEE_THROUGH_STEALTH)] > 0) raw.sight.flags |= SightSeesThroughStealth;

                // An owner's own meter doesn't replicate back to it; read the local copy for the owning client.
                switch (champion.meter) {
                    case MeterKind::Strix:
                        raw.meters.meter = local ? static_cast<const ATgPawn_Owl*>(pawn)->m_fOwlStealthJuice : static_cast<const ATgPawn_Owl*>(pawn)->r_fRemoteOwlStealthJuice;
                        break;
                    case MeterKind::Koga:
                        raw.meters.meter = local ? static_cast<const ATgPawn_Koga*>(pawn)->m_fStamina : static_cast<const ATgPawn_Koga*>(pawn)->r_fRemoteStamina;
                        break;
                    case MeterKind::Imani: {
                        const auto* imani = champion.avatar ? static_cast<const ATgPawn_ImaniAvatar*>(pawn)->r_CachedImani : static_cast<const ATgPawn_Imani*>(pawn);
                        if (!imani) break;
                        if (imani->r_eSummoningState == ESummonState::ESS_Active) raw.meters.meter = imani->r_fDragonTimePercentRemaining;
                        raw.meters.meter2 = imani->r_bInClearcast ? 1.0f : 0.0f;
                        break;
                    }
                    case MeterKind::Vora:
                        raw.meters.meter = static_cast<float>(static_cast<const ATgPawn_Corrupter*>(pawn)->r_nCorruptionStacks);
                        break;
                    case MeterKind::Caspian:
                        raw.meters.meter = static_cast<float>(static_cast<const ATgPawn_Caspian*>(pawn)->r_nCurrentInhandStacks);
                        break;
                    case MeterKind::Azaan:
                        raw.meters.meter = static_cast<const ATgPawn_Azaan*>(pawn)->r_fIreBuff;
                        break;
                    case MeterKind::Furia:
                        raw.meters.meter = static_cast<const ATgPawn_Furia*>(pawn)->r_fHolyWrathBuff;
                        break;
                    case MeterKind::Raum:
                        raw.meters.meter = static_cast<float>(static_cast<const ATgPawn_Raum*>(pawn)->r_nCurrentShardStacks);
                        raw.meters.meter2 = static_cast<const ATgPawn_Raum*>(pawn)->r_fSpinUpPct;
                        break;
                    case MeterKind::Khan:
                        raw.meters.meter = static_cast<const ATgPawn_Vanguard*>(pawn)->r_bShieldWasDestroyed ? 1.0f : 0.0f;
                        break;
                    case MeterKind::Tiberius: {
                        const auto* tiberius = static_cast<const ATgPawn_Tiberius*>(pawn);
                        raw.meters.meter = static_cast<float>(tiberius->r_nRemainingUltCharges);
                        raw.meters.most = static_cast<std::uint8_t>(std::clamp(tiberius->r_nMaxUltCharges, 0, 255));
                        // It keeps its last value once the ultimate is over.
                        if (tiberius->r_nRemainingUltCharges > 0) raw.meters.meter2 = UltimateLeft(tiberius, local);
                        break;
                    }
                    default:
                        break;
                }

                switch (champion.marks) {
                    case ChampionMarks::Omen:
                        std::memcpy(raw.championPawns, static_cast<const ATgPawn_Omen*>(pawn)->r_nMarkedPawnIds, sizeof(ATgPawn_Omen::r_nMarkedPawnIds));
                        break;
                    case ChampionMarks::Lillith:
                        std::memcpy(raw.championPawns, static_cast<const ATgPawn_Vampire*>(pawn)->r_nMarkedPawnIds, sizeof(ATgPawn_Vampire::r_nMarkedPawnIds));
                        break;
                    case ChampionMarks::Lex: {
                        const auto* lex = static_cast<const ATgPawn_Lex*>(pawn);
                        std::memcpy(raw.championInfos, lex->r_TargetsPlayerInfo, sizeof(raw.championInfos));
                        for (int target = 0; target < 5; ++target)
                            raw.championCounts[target] = static_cast<int>(lex->r_TargetStates[target].GetValue()) + 1;
                        break;
                    }
                    case ChampionMarks::Seris:
                        std::memcpy(raw.championPawns, static_cast<const ATgPawn_Oracle*>(pawn)->r_SoulStackTargetPawnId, sizeof(raw.championPawns));
                        std::memcpy(raw.championCounts, static_cast<const ATgPawn_Oracle*>(pawn)->r_SoulStackTargetCount, sizeof(raw.championCounts));
                        break;
                    default:
                        break;
                }

                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadSlowInfo(const ATgRepInfo_Player* info, SlowInfoReading& reading) noexcept {
            constexpr int Cards[5] = {5, 19, 20, 21, 22};
            constexpr int Devices[5] = {1, 2, 3, 4, 16};
            constexpr int Talent = 26;

            __try {
                auto& loadout = reading.loadout;
                for (int i = 0; i < 5; ++i) {
                    const auto& card = info->r_PlayerDevices[Cards[i]];
                    loadout.cards[i] = card.CurrentDeviceId;
                    loadout.cardLevels[i] = static_cast<std::uint8_t>(card.Level);
                    loadout.devices[i] = info->r_PlayerDevices[Devices[i]].CurrentDeviceId;
                }
                loadout.talent = info->r_PlayerDevices[Talent].CurrentDeviceId;
                for (int i = 0; i < 4; ++i) {
                    loadout.items[i] = info->r_TempItems[i].nDevId;
                    loadout.itemRanks[i] = static_cast<std::uint8_t>(info->r_TempItems[i].nRank);
                }

                reading.credits = info->r_nCredits;
                reading.earned = info->r_nEarnedCredits;
                reading.spent = info->r_nTempCreditsSpent;
                reading.xp = info->r_nXp;
                reading.level = info->r_nLevel;
                reading.playerScore = info->r_nPlayerScore;
                reading.ping = info->Ping;
                reading.instruction = static_cast<std::uint8_t>(info->r_eCurrentGameModeInstruction.GetValue());

                for (std::size_t i = 0; i < PingSlots; ++i) {
                    const auto& ping = info->r_PingInfo[i];
                    reading.pings[i] = {ping.fStartTime, ping.vPingedLoc.X, ping.vPingedLoc.Y, ping.vPingedLoc.Z, static_cast<int>(ping.eType.GetValue()), ping.bPinging != 0};
                }
                reading.waypoint[0] = info->r_vWaypoint.X;
                reading.waypoint[1] = info->r_vWaypoint.Y;
                reading.waypoint[2] = info->r_vWaypoint.Z;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        struct RawObjective {
            ObjectiveReading reading{};
            const void* attacking = nullptr;
            const void* capturing = nullptr;
        };

        bool ReadObjective(const ATgRepInfo_Game* game, float startTime, RawObjective& raw) noexcept {
            const auto endsAt = [startTime](bool running, float seenAt, float left) { return running && seenAt > 0 ? seenAt - startTime + left : 0.0f; };

            __try {
                auto& record = raw.reading.record;
                record.clockState = static_cast<std::uint8_t>(game->r_nMissionTimerState.GetValue());
                record.clockLeft = game->r_fMissionRemainingTime;
                record.clockLength = game->r_fMissionTime;
                record.clockEndsAt = endsAt(game->r_nMissionTimerState.GetValue() == EMissionTimerState::MTS_RUNNING, game->c_fMissionTimeSeconds, game->r_fMissionRemainingTime);
                record.secondState = static_cast<std::uint8_t>(game->r_nSecondaryTimerState.GetValue());
                record.secondLeft = game->r_fSecondaryRemainingTime;
                record.secondLength = game->r_fSecondaryTime;
                record.secondEndsAt = endsAt(game->r_nSecondaryTimerState.GetValue() == EMissionTimerState::MTS_RUNNING, game->c_fSecondaryMissionTimeSeconds, game->r_fSecondaryRemainingTime);
                record.pointOvertime = game->r_fCapturePointOvertimeStartDuration;
                record.payloadOvertime = game->r_fPayloadOvertimeStartDuration;
                record.roundState = static_cast<std::uint8_t>(game->r_nRoundLimitTimerState.GetValue());
                record.roundElapsed = game->r_fRoundLimitElapsed;
                record.roundLength = game->r_fRoundLimitDuration;
                record.payload = game->r_fPayloadProgressPercent;
                record.checkpoint1 = game->r_fCheckpoint1Percent;
                record.checkpoint2 = game->r_fCheckpoint2Percent;
                record.pushDistance = game->r_fTF1PayloadPushDistance;
                record.potgAt = game->r_fPlayOfTheGameTimeStamp;
                raw.reading.potgPawn = game->r_nPlayOfTheGamePawnId;
                record.potgLane = game->r_nPlayOfTheGameMapLane;
                record.objectiveLeft = game->r_nRemainingObjectiveTime;
                record.objectiveTotal = game->r_nTotalObjectiveTime;
                record.attackDefendLeft = game->r_nChaosRemainingAttackDefendTime;
                record.checkpoints[0] = game->r_nCurrentCheckpoint[0];
                record.checkpoints[1] = game->r_nCurrentCheckpoint[1];
                record.phase = static_cast<std::uint8_t>(game->r_eGameTimerState.GetValue());
                record.gameType = static_cast<std::uint8_t>(game->r_GameType.GetValue());
                record.gameMode = static_cast<std::uint8_t>(game->r_GameMode.GetValue());
                record.lastAttacker = game->r_nLastRoundAttacker;
                record.lastWinner = game->r_nLastRoundWinner;

                std::uint32_t flags = 0;
                if (game->r_bOvertime) flags |= ObjectiveOvertime;
                if (game->r_bCapturePointOvertime) flags |= ObjectivePointOvertime;
                if (game->r_bSuddenDeath) flags |= ObjectiveSuddenDeath;
                if (game->r_bRoundEnding) flags |= ObjectiveRoundEnding;
                if (game->r_bSpawnGatesOpen) flags |= ObjectiveGatesOpen;
                if (game->r_bAttackersSpawnGatesOpen) flags |= ObjectiveAttackerGatesOpen;
                if (game->r_bDefendersSpawnGatesOpen) flags |= ObjectiveDefenderGatesOpen;
                if (game->r_bSpawnGatesOpenedAtLeastOnce) flags |= ObjectiveGatesOpenedOnce;
                if (game->r_bIsFirstRound) flags |= ObjectiveFirstRound;
                if (game->r_bCheckpoint1Reached) flags |= ObjectiveCheckpoint1;
                if (game->r_bCheckpoint2Reached) flags |= ObjectiveCheckpoint2;
                if (game->bMatchIsOver) flags |= ObjectiveMatchOver;
                record.flags = flags;

                raw.reading.persistentText = game->r_nPersistentTextID;
                raw.reading.alertText = game->r_nAlertTextID;
                raw.reading.alertIncrement = game->r_nAlertIncrement;
                raw.reading.pointOvertimeSteps = game->r_nCapturePointOvertimeStateChange;
                raw.reading.payloadOvertimeSteps = game->r_nPayloadOvertimeStateChange;
                raw.attacking = game->r_AttackingTaskForce;
                raw.capturing = game->r_CapturingTaskForce;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadTeam(const ATgRepInfo_TaskForce* team, TeamObjectiveRecord& record, bool* surrendering) noexcept {
            __try {
                record = {team->TeamIndex, team->r_nScore, team->r_fTickets, team->r_nPhaseTickets, team->r_fSecondaryScore, team->r_nScorePercent};
                *surrendering = team->r_bIsSurrendering != 0;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadCapturePoint(const ATgChaosCapturePoint* point, int objectIndex, CapturePointRecord& record) noexcept {
            __try {
                if (point->ObjectInternalInteger != objectIndex) return false;
                record = {point->r_fCapturedPct, point->r_nControllingTaskForceIndex, point->r_nContestingTaskForceIndex, static_cast<std::uint8_t>(point->r_eStatus.GetValue()), static_cast<std::uint8_t>(point->r_nControllingTaskForceCount)};
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        struct RawDeployable {
            DeployableRecord record{};
            float lifespanSync = 0.0f;
            const void* owner = nullptr;
            const void* team = nullptr;
            const ATgDeployable* actor = nullptr;
        };

        bool ReadDeployable(const ATgRepInfo_Deployable* info, int objectIndex, RawDeployable& raw) noexcept {
            __try {
                if (info->ObjectInternalInteger != objectIndex) return false;
                auto& record = raw.record;
                record.id = info->r_nUniqueDeployableId;
                record.type = info->r_nDeployableId;
                record.x = info->r_ApproxLocation.X;
                record.y = info->r_ApproxLocation.Y;
                record.z = info->r_ApproxLocation.Z;
                record.lifespan = info->r_fLifespanInitial;
                record.health = static_cast<std::uint16_t>(std::clamp(info->r_nHealthCurrent, 0, 65535));
                record.maxHealth = static_cast<std::uint16_t>(std::clamp(info->r_nHealthMaximum, 0, 65535));

                std::uint8_t flags = 0;
                if (info->r_bInDestroyedState) flags |= DeployableDestroyed;
                if (info->r_bOwnedByTaskforce) flags |= DeployableTeamOwned;
                if (info->r_bMinimapOnlyOwnerSee) flags |= DeployableOwnerSeesOnMap;
                record.flags = flags;
                record.mapVisible = static_cast<std::uint8_t>((info->r_bVisibleOnMap[0] ? 1 : 0) | (info->r_bVisibleOnMap[1] ? 2 : 0) | (info->r_bVisibleOnMap[2] ? 4 : 0));
                record.icon = static_cast<std::uint8_t>(info->r_eDeployableOverlayIcon.GetValue());
                record.state = static_cast<std::uint8_t>(info->r_eDeployableOverlayState.GetValue());

                raw.lifespanSync = info->r_fLifespanSync;
                raw.owner = info->r_InstigatorInfo;
                raw.team = info->r_TaskforceInfo;
                raw.actor = info->r_DeployableOwner;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        std::int16_t Degrees(double radians) {
            constexpr double DegreesPerRadian = 57.29577951308232;
            const double degrees = radians * DegreesPerRadian;
            return std::isfinite(degrees) ? static_cast<std::int16_t>(std::lround(std::clamp(degrees, -180.0, 180.0))) : std::int16_t{0};
        }

        std::int16_t SignedRotationDegrees(int rotation) {
            return static_cast<std::int16_t>(std::lround(std::remainder(Math::RotationDegrees(rotation), 360.0f)));
        }

        // Extracts position, uniform scale, and Euler angles from a component's row-major LocalToWorld matrix.
        MeshPlace PlaceOf(const FMatrix& m) {
            const auto length = [](const FPlane& p) { return std::sqrt(static_cast<double>(p.X) * p.X + static_cast<double>(p.Y) * p.Y + static_cast<double>(p.Z) * p.Z); };
            const double scale = length(m.XPlane);
            const double sy = length(m.YPlane);
            const double sz = length(m.ZPlane);
            if (!(scale > 0) || !(sy > 0) || !(sz > 0)) return {};

            const double xx = m.XPlane.X / scale;
            const double xy = m.XPlane.Y / scale;
            const double xz = m.XPlane.Z / scale;
            const double pitch = std::atan2(xz, std::sqrt(xx * xx + xy * xy));
            const double yaw = std::atan2(xy, xx);
            const double rollY[3] = {-std::sin(yaw), std::cos(yaw), 0.0};
            const double roll = std::atan2((m.ZPlane.X * rollY[0] + m.ZPlane.Y * rollY[1]) / sz, (m.YPlane.X * rollY[0] + m.YPlane.Y * rollY[1]) / sy);
            const auto widthPercent = static_cast<std::int16_t>(std::lround(std::clamp(sy / scale * 100, 1.0, 32767.0)));
            return {m.WPlane.X, m.WPlane.Y, m.WPlane.Z, static_cast<float>(scale), Degrees(yaw), Degrees(pitch), Degrees(roll), widthPercent};
        }

        bool ReadDeployablePlace(const ATgDeployable* actor, int objectIndex, float startTime, DeployableRecord& record, PieceRecord& piece) noexcept {
            __try {
                if (actor->ObjectInternalInteger != objectIndex || actor->bDeleteMe) return false;

                const float deploySeconds = actor->r_fTimeToDeploySecs;
                record.deployCentis = deploySeconds > 0 && deploySeconds < 600 ? static_cast<std::uint16_t>(std::lround(deploySeconds * 100)) : 0;
                record.x = actor->Location.X;
                record.y = actor->Location.Y;
                record.z = actor->Location.Z;
                record.flags |= DeployableExact;

                piece.kind = static_cast<std::uint8_t>(PieceKind::Deployable);
                piece.x = record.x;
                piece.y = record.y;
                piece.z = record.z;
                piece.yaw = SignedRotationDegrees(actor->Rotation.Yaw);
                piece.pitch = SignedRotationDegrees(actor->Rotation.Pitch);
                piece.bornAt = actor->CreationTime - startTime;
                if (const auto* mesh = actor->c_Mesh) {
                    piece.mesh = PlaceOf(mesh->LocalToWorld);
                    piece.flags |= PieceMeshRead;
                }
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadBombBag(const ATgDeploy_BombQueenBombBag* bag, int objectIndex, BombBagRecord& record) noexcept {
            __try {
                if (bag->ObjectInternalInteger != objectIndex || bag->bDeleteMe) return false;

                ArrayView<FVector> points{};
                std::memcpy(&points, &bag->m_vDeployLocations, sizeof(points));
                if (points.count != static_cast<int>(BombBagBombs) || points.capacity < points.count || !points.data) return false;

                for (std::size_t i = 0; i < BombBagBombs; ++i) {
                    const FVector& point = points.data[i];
                    record.points[i][0] = point.X;
                    record.points[i][1] = point.Y;
                    record.points[i][2] = point.Z;
                }
                record.focus[0] = bag->Location.X + bag->m_vSpawnFocusOffset.X;
                record.focus[1] = bag->Location.Y + bag->m_vSpawnFocusOffset.Y;
                record.focus[2] = bag->Location.Z + bag->m_vSpawnFocusOffset.Z;
                record.speed = bag->m_fBombInitVelocity;
                record.fuse = bag->m_fBombExplodeTime;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // Hands over the spots that burn hotter than heats says and keeps that there, one over the game's level as 0 is out.
        template<class Heats, class Add>
        bool ReadFireSpots(const ATgDeploy_EffectSpots* fire, int objectIndex, Heats& heats, Add&& add) noexcept {
            static_assert(std::tuple_size_v<Heats> == std::extent_v<decltype(ATgDeploy_EffectSpots::r_EffectSpots)>);
            __try {
                if (fire->ObjectInternalInteger != objectIndex || fire->bDeleteMe || fire->m_bInDestroyedState) return false;
                for (std::size_t i = 0; i < heats.size(); ++i) {
                    const FEffectSpotInfo& spot = fire->r_EffectSpots[i];
                    const auto heat = static_cast<std::uint8_t>(spot.bIsActive ? std::clamp(spot.nIntensityLevel, 0, 254) + 1 : 0);
                    if (heat == heats[i]) continue;
                    heats[i] = heat;
                    if (heat) add({0, 0, spot.vLocation.X, spot.vLocation.Y, spot.vLocation.Z, spot.fRadius, SignedRotationDegrees(spot.rRotation.Yaw), SignedRotationDegrees(spot.rRotation.Pitch), SignedRotationDegrees(spot.rRotation.Roll), static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(heat - 1)});
                }
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        // TgPawn.UpdateObscuringDeployableState: only smoke of their own side, not a neutral one.
        bool InFriendlySmoke(const ATgPawn* pawn) {
            if (pawn->m_bDisableVolumeStealth) return false;
            const auto* info = static_cast<const ATgRepInfo_Player*>(pawn->PlayerReplicationInfo);
            return info && info->r_TaskForce && std::ranges::any_of(pawn->r_ObscuringDeployables, [info](const ATgDeployable* smoke) { return smoke && !smoke->m_bInDestroyedState && !smoke->m_bIsNeutralObscuringDeployable && smoke->r_DRI && smoke->r_DRI->r_TaskforceInfo == info->r_TaskForce; });
        }

        int ReadPawnList(const ATgRepInfo_Game* game, const APawn** pawns, int room) noexcept {
            int count = 0;
            __try {
                const AWorldInfo* world = game->WorldInfo;
                for (const APawn* pawn = world ? world->PawnList : nullptr; pawn && count < room; pawn = pawn->NextPawn)
                    pawns[count++] = pawn;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            return count;
        }

        struct RawPet {
            PieceRecord record{};
            const void* owner = nullptr;
            const void* cloneOf = nullptr;
        };

        bool ReadPet(const ATgPawn* pawn, int objectIndex, float startTime, RawPet& raw) noexcept {
            __try {
                if (pawn->ObjectInternalInteger != objectIndex || pawn->bDeleteMe) return false;

                auto& record = raw.record;
                record.id = pawn->r_nPawnId;
                record.bot = pawn->r_nProfileId;
                record.skin = pawn->r_nSkinId;
                record.x = pawn->Location.X;
                record.y = pawn->Location.Y;
                record.z = pawn->Location.Z;
                record.bornAt = pawn->CreationTime - startTime;
                record.yaw = SignedRotationDegrees(pawn->Rotation.Yaw);
                record.pitch = SignedRotationDegrees(pawn->Rotation.Pitch);

                const float most = pawn->r_fCachedMaxHealth > 0 ? pawn->r_fCachedMaxHealth : static_cast<float>(pawn->HealthMax);
                record.health = static_cast<std::uint16_t>(std::clamp(pawn->Health, 0, 65535));
                record.maxHealth = static_cast<std::uint16_t>(std::clamp(most, 0.0f, 65535.0f));
                if (pawn->Health <= 0) record.flags |= PieceDead;
                if (const auto* mesh = pawn->Mesh) {
                    record.mesh = PlaceOf(mesh->LocalToWorld);
                    record.flags |= PieceMeshRead;
                }
                raw.owner = pawn->r_Owner;
                raw.cloneOf = pawn->r_CloneParentPRI;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        const void* TaskForceOf(const ATgRepInfo_Player* info) noexcept {
            __try {
                return info ? info->r_TaskForce : nullptr;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        bool ReadProjectileIndex(const ATgPlayerController* controller, int objectIndex, int* index, int* firstValid) noexcept {
            __try {
                if (controller->ObjectInternalInteger != objectIndex) return false;
                *index = controller->r_nFlashSimProjIdx;
                *firstValid = controller->r_nFirstValidProjIdx;
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        bool ReadProjectile(const ATgPlayerController* controller, int slot, ProjectileRecord& record) noexcept {
            __try {
                const auto& info = controller->r_FlashProjectileEx[slot];
                record.word = controller->r_nFlashProjectile[slot];
                record.fireMode = info.nOwnerFireModeId;
                record.x = info.vLocation.X;
                record.y = info.vLocation.Y;
                record.z = info.vLocation.Z;
                record.vx = info.vVelocity.X;
                record.vy = info.vVelocity.Y;
                record.vz = info.vVelocity.Z;
                record.dx = info.vDirectionMunged.X;
                record.dy = info.vDirectionMunged.Y;
                record.dz = info.vDirectionMunged.Z;
                record.actor = info.nActorID;
                record.request = info.nClientFireRequestId;
                record.actorType = static_cast<std::uint8_t>(info.ActorType.GetValue());
                record.generic1 = info.fGeneric1;
                record.generic2 = info.fGeneric2;
                record.dilation = info.fTimeDilation;
                record.type = static_cast<std::uint8_t>((record.word >> 4) & 15);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return false;
            }
        }

        const UObject* FindScene(const UUIGameMoviePlayer* movie, ClassName& wanted) {
            constexpr int MostScenes = 512;
            const auto& scenes = movie->m_Scenes;
            const int entries = scenes.GetMaxIndex();
            const auto* elements = scenes.GetElements();
            const std::uint32_t* allocated = scenes.GetAllocationData();
            if (entries < 0 || entries > MostScenes || !elements || !allocated) return nullptr;

            for (int entry = 0; entry < entries; ++entry) {
                if (!(allocated[entry >> 5] & (1u << (entry & 31)))) continue;
                const UObject* scene = elements[entry].Pair.Value;
                if (scene && OfClass(scene, wanted)) return scene;
            }
            return nullptr;
        }

    } // namespace

    void AskAhead(std::span<const Expected> players) noexcept {
        using ReadAhead::Ask;
        using ReadAhead::AskBetween;
        using ReadAhead::AskFor;

        Registry registry{};
        if (UObject::GObjects) std::memcpy(&registry, UObject::GObjects, sizeof(registry));
        const auto askForObject = [&registry](const UObject* object, int index) {
            AskFor(object, &UObject::ObjectInternalInteger, &UObject::Class);
            Ask(registry.data + index, sizeof(void*));
        };

        for (const Expected& player : players) {
            askForObject(player.info, player.infoIndex);
            AskFor(player.info, &ATgRepInfo_Player::RemoteRole, &ATgRepInfo_Player::PlayerName, &ATgRepInfo_Player::PlayerID, &ATgRepInfo_Player::r_nPlayerId, &ATgRepInfo_Player::r_nMaxArmor, &ATgRepInfo_Player::r_TaskForce, &ATgRepInfo_Player::r_Scores, &ATgRepInfo_Player::r_PawnOwner, &ATgRepInfo_Player::r_nUltimateCharge);
            if (player.info) Ask(player.info->r_PlayerDeviceAmmo, (static_cast<std::size_t>(ETG_EQUIP_POINT::EQP_SUPPORT02) + 1) * sizeof(int));
            if (!player.pawn) continue;

            askForObject(player.pawn, player.pawnIndex);
            AskFor(player.pawnClass, &UClass::SuperField);
            // An actor's bits, which can't be pointed at, follow its timers.
            AskFor(player.pawn, &ATgPawn::Location, &ATgPawn::Physics, &ATgPawn::Timers, &ATgPawn::WorldInfo, &ATgPawn::BaseEyeHeight, &ATgPawn::Health, &ATgPawn::PlayerReplicationInfo, &ATgPawn::Mesh);
            AskFor(player.pawn, &ATgPawn::r_nPawnId, &ATgPawn::r_fCachedMaxHealth, &ATgPawn::r_EquipDeviceInfo, &ATgPawn::r_nFlashQueIndex, &ATgPawn::r_nFlashEvent, &ATgPawn::r_ObscuringDeployables, &ATgPawn::r_DeathInfo, &ATgPawn::r_CloneParentPRI);
            AskFor(player.pawn, &ATgPawn_Character::r_nInHandMaxAmmo, &ATgPawn_Character::r_nEquippedEmotes);
            // From the states to the bits behind them, and so on for what else lies close together.
            AskBetween(&player.pawn->r_eGrabState, &player.pawn->r_nPhysTweenFlags);
            AskBetween(&player.pawn->m_TargetNetReceiveRotation, &player.pawn->r_nPackedPitchYawForSpectate);
            AskBetween(&player.pawn->m_rVisualRecoil, &player.pawn->m_VisualRecoilApplied + 1);
            AskBetween(&player.pawn->m_fLastCapturePointReclaimedTime, &player.pawn->r_nCriticalHit + 1);
            for (const auto property : {ETG_PAWN_PROPERTIES::TGPIDX_MANA, ETG_PAWN_PROPERTIES::TGPIDX_SHIELD, ETG_PAWN_PROPERTIES::TGPIDX_SOUL_ARMOR})
                Ask(&player.pawn->r_CurrentPropValues[static_cast<std::size_t>(property)], sizeof(float));

            askForObject(player.cylinder, player.cylinderIndex);
            AskFor(player.cylinder, &UCylinderComponent::Bounds);
            AskFor(player.mesh, &USkeletalMeshComponent::Animations, &USkeletalMeshComponent::AnimTickArray);
        }
    }

    float ReadRoundSetupTimer(const UUIGameMoviePlayer* movie, ClassName& scoreScene) noexcept {
        constexpr float LongestSetup = 600.0f;

        __try {
            const auto* scene = static_cast<const UUIHudScore*>(FindScene(movie, scoreScene));
            const float left = scene ? scene->m_fSetupTimer : 0.0f;
            return std::isfinite(left) && left > 0 && left <= LongestSetup ? left : 0.0f;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0.0f;
        }
    }

    UGFxObject* ReadLoadoutLabel(const UUIGameMoviePlayer* movie, ClassName& cardScene, int& loadout) noexcept {
        static_assert(offsetof(UUIHudCards, m_nLoadout) == 0x1F0 && offsetof(UUIHudCards, m_mcLoadout) == 0x20C);
        __try {
            const auto* scene = static_cast<const UUIHudCards*>(FindScene(movie, cardScene));
            if (!scene) return nullptr;
            loadout = scene->m_nLoadout;
            return scene->m_mcLoadout;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    bool ReadLabel(UGFxObject* label, UFunction* getText, UGFxObject_GetText_Params& params) noexcept {
        __try {
            label->ProcessEvent(getText, &params);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadPawn(const ATgPawn_Character* pawn, PawnReading& reading) noexcept {
        __try {
            const float* properties = pawn->r_CurrentPropValues;
            reading.health = pawn->Health;
            reading.maxHealth = pawn->r_fCachedMaxHealth;
            reading.shield = properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SHIELD)];
            reading.maxShield = properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SHIELD_MAX)];
            reading.armor = properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_SOUL_ARMOR)];
            reading.mana = properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_MANA)];
            reading.maxMana = properties[static_cast<int>(ETG_PAWN_PROPERTIES::TGPIDX_MANA_MAX)];
            reading.maxAmmo = pawn->r_nInHandMaxAmmo;
            reading.stealth = static_cast<std::uint8_t>(pawn->r_eIsStealthed.GetValue());
            reading.stun = static_cast<std::uint8_t>(pawn->r_eCurrentStunType.GetValue());
            reading.mount = static_cast<std::uint8_t>(pawn->r_eMountState.GetValue());
            std::memcpy(reading.emotes.data(), pawn->r_nEquippedEmotes, sizeof(reading.emotes));

            std::uint32_t flags = (pawn->r_nCriticalHit & 3u) << StateCritShift;
            if (pawn->Health <= 0 || pawn->r_DeathInfo.bDead) flags |= StateDead;
            if (pawn->r_bIsLifted) flags |= StateLifted;
            if (pawn->r_bIsBanished) flags |= StateBanished;
            if (pawn->r_bIsAFK) flags |= StateAfk;
            if (pawn->r_bIsInItemShop) flags |= StateInShop;
            if (pawn->r_eGrabState.GetValue() != EGrabState::GRAB_None) flags |= StateGrabbed;
            if (pawn->r_eChargeState.GetValue() != EChargeState::CHARGE_None) flags |= StateCharging;
            if (pawn->r_bInCombatFlag) flags |= StateInCombat;
            if (pawn->r_bNearCapturePoint) flags |= StateNearPoint;
            if (pawn->r_bNearPayload) flags |= StateNearPayload;
            if (pawn->r_bVisibleToEnemies) flags |= StateVisibleToEnemies;
            reading.flags = flags;

            std::uint32_t conditions = ConditionsKept | (static_cast<std::uint32_t>(pawn->r_eDeathReason.GetValue()) & ConditionDeathMask) << ConditionDeathShift;
            if (pawn->r_bIsDazed) conditions |= ConditionDazed;
            if (pawn->r_bIsMarked) conditions |= ConditionMarked;
            if (pawn->r_bIsBleeding) conditions |= ConditionBleeding;
            if (pawn->r_bIsOnFire) conditions |= ConditionOnFire;
            if (pawn->r_bIsRooted) conditions |= ConditionRooted;
            if (pawn->r_bIsKnockedBack) conditions |= ConditionKnockedBack;
            if (pawn->r_bIsPoisoned) conditions |= ConditionPoisoned;
            if (pawn->r_bIsSlowed) conditions |= ConditionSlowed;
            if (pawn->r_bIsFrozen) conditions |= ConditionFrozen;
            if (pawn->r_bIsCCImmune) conditions |= ConditionImmune;
            if (pawn->r_bCrippled) conditions |= ConditionCrippled;
            if (pawn->r_bIsInSelfKnockBack) conditions |= ConditionThrownByOwn;
            if (pawn->r_bSilenced) conditions |= ConditionSilenced;
            if (pawn->r_bDisarmed) conditions |= ConditionDisarmed;
            if (pawn->r_bIsFlashBang) conditions |= ConditionBlinded;
            if (InFriendlySmoke(pawn)) conditions |= ConditionInSmoke;
            reading.conditions = conditions;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadInfo(const ATgRepInfo_Player* info, InfoReading& reading) noexcept {
        __try {
            reading.ult = info->r_nUltimateCharge;
            reading.ultRequired = info->r_nRequiredUltimateCharge;
            reading.ultReadyIn = info->r_fUltReadyInSecs;
            reading.streak = info->r_nKillstreak;
            reading.maxArmor = info->r_nMaxArmor;
            reading.ammo = info->r_PlayerDeviceAmmo[static_cast<int>(ETG_EQUIP_POINT::EQP_AUTO)];
            reading.respawnIn = info->r_fReviveSecs;

            std::uint32_t flags = static_cast<std::uint32_t>(info->r_nSurrenderVote & 3u) << StateSurrenderShift | static_cast<std::uint32_t>(info->r_nVisibilityMask) << StateVisibilityShift;
            for (int team = 0; team < 3; ++team) {
                if (info->r_bVisibleOnMap[team]) flags |= 1u << (StateMapVisibleShift + team);
            }
            if (info->r_bNeedsHealing) flags |= StateNeedsHealing;
            if (info->r_bDisconnected) flags |= StateDisconnected;
            if (info->r_IsRevealed) flags |= StateRevealed;
            if (info->r_bUltimateIsReady) flags |= StateUltReady;
            reading.flags = flags;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadCharges(const ATgRepInfo_Player* info, ChargesRecord& charges) noexcept {
        static_assert(static_cast<int>(ETG_EQUIP_POINT::EQP_SUPPORT02) == 18);
        __try {
            for (std::size_t index = 0; index < ChargeSlots; ++index)
                charges.left[index] = static_cast<std::uint8_t>(std::clamp(info->r_PlayerDeviceAmmo[AbilityEquipSlots[index]], 0, 255));
            charges.otherRounds = static_cast<std::uint16_t>(std::clamp(info->r_PlayerDeviceAmmo[static_cast<int>(ETG_EQUIP_POINT::EQP_SUPPORT02)], 0, 65535));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadVisualRecoil(const ATgPawn* pawn, VisualRecoil& kick) noexcept {
        __try {
            kick.curves = pawn->m_VisualRecoilApplied;
            kick.turn = pawn->m_rVisualRecoil;
            kick.appliedAt = pawn->m_fVisualRecoilApplicationTime;
            kick.length = pawn->m_fVisualRecoilDuration;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadFast(const ATgPawn* pawn, int objectIndex, bool own, const AController* controller, FastReading& reading) noexcept {
        __try {
            if (pawn->ObjectInternalInteger != objectIndex) return false;

            reading.queueIndex = pawn->r_nFlashQueIndex;
            reading.aimed = !own || (controller && controller->Pawn == pawn);
            if (!reading.aimed) return true;

            if (own) {
                reading.yaw = controller->Rotation.Yaw;
                reading.pitch = controller->Rotation.Pitch;
            } else {
                // Target rotation stays unset until a first turn arrives and is unused when smoothing is off.
                reading.yaw = pawn->m_bUseSmoothNetReceiveRotation && pawn->m_nNetRotationCount > 0 ? pawn->m_TargetNetReceiveRotation.Yaw : pawn->Rotation.Yaw;
                reading.pitch = pawn->m_UnpackedRemoteViewPitch;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool SampleRecoilCurve(UTgGameplayCurvesSet_RecoilVisual* curves, UFunction* getDistributionValue, std::int16_t (&samples)[RecoilCurveSamples]) noexcept {
        __try {
            UTgGameplayCurvesSet_GetDistributionValue_Params params{};
            for (std::size_t index = 0; index < RecoilCurveSamples; ++index) {
                std::memcpy(&params.Distribution, reinterpret_cast<const std::byte*>(curves) + RecoilApplicationCurveOffset, sizeof(params.Distribution));
                params.T = static_cast<float>(index) / (RecoilCurveSamples - 1);
                curves->ProcessEvent(getDistributionValue, &params);
                const float value = std::isfinite(params.ReturnValue) ? params.ReturnValue * RecoilCurveScale : 0.0f;
                samples[index] = static_cast<std::int16_t>(std::clamp(value, -32767.0f, 32767.0f));
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadRingEntry(const ATgPawn* pawn, std::size_t slot, RingEntry& entry) noexcept {
        __try {
            entry.location = pawn->r_vFlashLocation[slot];
            entry.direction = pawn->r_vFlashRayDir[slot];
            entry.refire = pawn->r_vFlashRefireTime[slot];
            entry.info = pawn->r_nFlashFireInfo[slot];
            entry.multiRange = pawn->r_fFireMultiMaxRange;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadFireMulti(const ATgPawn* pawn, PelletRecord& volley) noexcept {
        __try {
            std::memcpy(volley.reaches, pawn->r_nPackedFireMultiRanges, sizeof(volley.reaches));
            volley.range = pawn->r_fFireMultiMaxRange;
            volley.seed = pawn->r_nFireMultiSeed;
            volley.spread = pawn->r_fFireMultiSpreadAngle;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    int ReadSummonEvents(Summon& summon, std::array<SummonEvent, RingSize>& out) noexcept {
        __try {
            const auto* pawn = static_cast<const ATgPawn*>(summon.pawn.object);
            if (pawn->ObjectInternalInteger != summon.pawn.index || pawn->bDeleteMe) return -1;

            const std::int64_t newest = pawn->r_nFlashQueIndex;
            std::int64_t first = newest + 1;
            if (summon.read && newest >= summon.lastFlash)
                first = summon.lastFlash + 1;
            else if (!summon.read && summon.fromStart)
                first = 0;

            first = (std::max)({first, newest - RingSize + 1, static_cast<std::int64_t>(pawn->r_nFirstValidFlashEventIdx), std::int64_t{0}});
            summon.read = true;
            summon.lastFlash = newest;

            int count = 0;
            for (auto sequence = first; sequence <= newest; ++sequence) {
                const auto slot = static_cast<std::size_t>(sequence % RingSize);
                auto& event = out[static_cast<std::size_t>(count++)];
                event.packed = static_cast<std::uint32_t>(pawn->r_nFlashEvent[slot]);
                event.target = pawn->r_pFlashTarget[slot];
                event.amount = pawn->r_vFlashRefireTime[slot];
                event.info = pawn->r_nFlashFireInfo[slot];
                event.location = pawn->r_vFlashLocation[slot];
                const auto equip = event.packed & 0xffu;
                event.device = equip < EquipSlots ? pawn->r_EquipDeviceInfo[equip].nDeviceId : 0;
            }
            return count;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return -1;
        }
    }

    void PawnPlayerTable::Clear() {
        if (entries_.empty()) {
            entries_.resize(4096);
        } else if (count_ > 0) {
            std::fill(entries_.begin(), entries_.end(), Entry{});
        }

        count_ = 0;
    }

    void PawnPlayerTable::Set(int pawnId, int playerId) {
        if (pawnId <= 0 || !playerId) return;
        if (entries_.empty()) entries_.resize(4096);

        const std::size_t mask = entries_.size() - 1;
        std::size_t slot = Hash(static_cast<std::uint32_t>(pawnId)) & mask;
        while (entries_[slot].pawnId != 0) {
            if (entries_[slot].pawnId == pawnId) {
                entries_[slot].playerId = playerId;
                return;
            }
            slot = (slot + 1) & mask;
        }
        if (count_ >= 2048) return;

        entries_[slot] = {pawnId, playerId};
        ++count_;
    }

    int PawnPlayerTable::Find(int pawnId) const {
        if (pawnId <= 0 || !count_ || entries_.empty()) return 0;

        const std::size_t mask = entries_.size() - 1;
        std::size_t slot = Hash(static_cast<std::uint32_t>(pawnId)) & mask;
        while (entries_[slot].pawnId != 0) {
            if (entries_[slot].pawnId == pawnId) return entries_[slot].playerId;
            slot = (slot + 1) & mask;
        }
        return 0;
    }

    std::size_t PawnPlayerTable::Hash(std::uint32_t x) noexcept {
        x ^= x >> 16;
        x *= 0x7feb352du;
        x ^= x >> 15;
        x *= 0x846ca68bu;
        x ^= x >> 16;
        return x;
    }

    std::span<Summon> ExtraReads::Summons() {
        return {summons_.data(), summonCount_};
    }

    const Summon* ExtraReads::FindSummon(int pawnId) const {
        const auto found = std::find_if(summons_.begin(), summons_.begin() + summonCount_, [pawnId](const Summon& summon) { return summon.pawnId == pawnId; });
        return pawnId > 0 && found != summons_.begin() + summonCount_ ? &*found : nullptr;
    }

    void ExtraReads::Reset() {
        playerCount_ = 0;
        deployableCount_ = 0;
        pawnCount_ = 0;
        summonCount_ = 0;
        fires_ = {};
        capturePoints_ = {};
        controller_ = {};
        lastProjectile_ = NoProjectileYet;
    }

    void ExtraReads::Record(Model& model, const ATgRepInfo_Game* game, PollRoster roster, const APlayerController* controller, const ATgRepInfo_Player* localInfo, float startTime, const PawnPlayerTable& pawnPlayers, std::size_t eventsRead) {
        constexpr std::size_t NoHeavyReadsAbove = 16;
        constexpr std::size_t NoReadsAbove = 64;
        if (!model.KeepsStats() || eventsRead > NoReadsAbove) return;

        if (roster.teams[0] && roster.teams[1] && roster.teamIndexes[1] < roster.teamIndexes[0]) {
            std::swap(roster.teams[0], roster.teams[1]);
            std::swap(roster.teamIndexes[0], roster.teamIndexes[1]);
        }

        const Poll poll{model, roster, pawnPlayers};
        if (model.KeepsStreams()) RecordProjectiles(poll, controller);
        for (auto& fire : fires_) {
            if (fire.actor.object) RecordFire(poll, fire, static_cast<float>(model.View().seconds));
        }

        for (const auto& entry : roster.entries) {
            if (!entry.pawn) continue;
            const bool effectsDue = model.EffectsReadDue(entry.id);
            const bool statusDue = model.StatusReadDue(entry.id);
            if (!effectsDue && !statusDue) continue;

            auto& player = GetPlayer(entry.id);
            const int pawnId = PawnId(entry.pawn);
            if (player.pawnId != pawnId) {
                player = {};
                player.id = entry.id;
                player.pawnId = pawnId;
                player.champion = ChampionReadsOf(entry.pawn);
            }
            if (effectsDue) {
                EffectList list{};
                if (ReadEffects(entry.pawn, player.effectManager, list)) model.SetEffects(entry.id, list);
            }
            if (statusDue) RecordStatus(poll, entry, player, entry.info == localInfo);
        }

        if (eventsRead > NoHeavyReadsAbove) return;

        if (model.ObjectiveReadDue()) {
            if (game) RecordObjective(poll, game, startTime);
        } else if (model.DeployablesReadDue()) {
            if (game) {
                std::array<PieceRecord, MaximumPiecesInFrame> pieces{};
                std::size_t count = 0;
                if (model.KeepsStreams()) RecordDeployables(poll, game, startTime, pieces, count);
                // What a summon does counts for its owner's stats.
                RecordPets(poll, game, startTime, pieces, count);
                if (model.KeepsStreams()) model.SetPieces(std::span<const PieceRecord>(pieces.data(), count));
            }
        } else {
            // Taking turns, as at a low frame rate there are more reads due than polls left for them.
            const std::size_t count = roster.entries.size();
            for (std::size_t tried = 0; tried < count; ++tried) {
                const std::size_t turn = (slowInfoTurn_ + tried) % count;
                const auto& entry = roster.entries[turn];
                if (!model.SlowInfoReadDue(entry.id)) continue;
                SlowInfoReading reading{};
                if (ReadSlowInfo(entry.info, reading)) model.SetSlowInfo(entry.id, reading);
                slowInfoTurn_ = turn + 1;
                break;
            }
        }
    }

    ExtraReads::Player& ExtraReads::GetPlayer(int id) {
        for (std::size_t i = 0; i < playerCount_; ++i) {
            if (players_[i].id == id) return players_[i];
        }
        if (playerCount_ < players_.size()) {
            auto& entry = players_[playerCount_++];
            entry = {};
            entry.id = id;
            return entry;
        }
        return players_.back();
    }

    int ExtraReads::PawnId(const ATgPawn* pawn) noexcept {
        __try {
            return pawn->r_nPawnId;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    std::uint8_t ExtraReads::SlotOfObject(const Poll& poll, const void* object) {
        if (!object) return NoStreamPlayer;
        for (const auto& entry : poll.roster.entries) {
            if (entry.pawn == object || entry.info == object) return poll.model.StreamSlot(entry.id);
        }
        return NoStreamPlayer;
    }

    std::uint8_t ExtraReads::TeamOfObject(const PollRoster& roster, const void* object) {
        if (object && object == roster.teams[0]) return static_cast<std::uint8_t>(roster.teamIndexes[0]);
        if (object && object == roster.teams[1]) return static_cast<std::uint8_t>(roster.teamIndexes[1]);
        return 0xff;
    }

    std::uint8_t ExtraReads::SlotOfPawnId(const Poll& poll, int pawnId) {
        const int player = poll.pawnPlayers.Find(pawnId);
        return player ? poll.model.StreamSlot(player) : NoStreamPlayer;
    }

    std::uint8_t ExtraReads::CountByte(int value) {
        return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
    }

    void ExtraReads::RecordStatus(const Poll& poll, const RosterEntry& entry, const Player& player, bool local) {
        RawStatus raw{};
        if (!ReadStatus(static_cast<const ATgPawn_Character*>(entry.pawn), entry.info, player.champion, local, raw)) return;

        StatusReading reading{};
        reading.meters = raw.meters;
        reading.sight = raw.sight;

        auto& marks = reading.marks;
        std::memcpy(marks.markedBy, raw.markedBy, sizeof(marks.markedBy));
        if (raw.byDruid) marks.flags |= MarkByDruid;

        const auto addSeers = [&](const void* const(&seers)[12], std::uint16_t& mask, std::uint8_t otherFlag) {
            for (const void* seer : seers) {
                if (!seer) continue;
                const auto slot = SlotOfObject(poll, seer);
                if (slot < StreamPlayers)
                    mask |= static_cast<std::uint16_t>(1u << slot);
                else
                    marks.flags |= otherFlag;
            }
        };

        addSeers(raw.walls, marks.seenThroughWalls, MarkWallsByOther);
        addSeers(raw.stealth, marks.seenThroughStealth, MarkStealthByOther);

        for (int i = 0; i < 5; ++i) {
            marks.marked[i] = SlotOfPawnId(poll, raw.marked[i].PawnId);
            marks.markedCounts[i] = CountByte(raw.marked[i].Count);
        }

        const auto kind = player.champion.marks;
        const bool lex = kind == ChampionMarks::Lex;
        const bool whoOnly = kind == ChampionMarks::Omen || kind == ChampionMarks::Lillith;
        for (int i = 0; i < 10; ++i) {
            const void* target = lex && i < 5 ? raw.championInfos[i] : nullptr;
            marks.champion[i] = lex ? SlotOfObject(poll, target) : SlotOfPawnId(poll, raw.championPawns[i]);
            marks.championCounts[i] = whoOnly ? (raw.championPawns[i] > 0 ? 1 : 0) : (lex && !target ? 0 : CountByte(raw.championCounts[i]));
        }

        poll.model.SetStatus(entry.id, reading);
    }

    void ExtraReads::RecordObjective(const Poll& poll, const ATgRepInfo_Game* game, float startTime) {
        RawObjective raw{};
        if (!ReadObjective(game, startTime, raw)) return;

        auto& record = raw.reading.record;
        const auto& roster = poll.roster;
        for (std::size_t i = 0; i < roster.teams.size(); ++i) {
            bool surrendering = false;
            if (roster.teams[i] && ReadTeam(roster.teams[i], record.teams[i], &surrendering) && surrendering) record.flags |= i ? ObjectiveTeam1Surrendering : ObjectiveTeam0Surrendering;
        }

        record.attackers = TeamOfObject(roster, raw.attacking);
        record.capturing = TeamOfObject(roster, raw.capturing);
        record.potgPlayer = SlotOfPawnId(poll, raw.reading.potgPawn);

        std::array<const ATgChaosCapturePoint*, 4> points{};
        const int count = ReadPointers(game->m_CapturePoints, points.data(), static_cast<int>(points.size()));
        record.pointCount = CountByte(count);
        for (int i = 0; i < count; ++i) {
            const auto index = static_cast<std::size_t>(i);
            auto& known = capturePoints_[index];
            if (Know(known, points[index], capturePointClass) && !ReadCapturePoint(points[index], known.index, record.points[index])) known = {};
        }

        poll.model.SetObjective(raw.reading);
    }

    void ExtraReads::RecordDeployables(const Poll& poll, const ATgRepInfo_Game* game, float startTime, std::array<PieceRecord, MaximumPiecesInFrame>& pieces, std::size_t& pieceCount) {
        std::array<const ATgRepInfo_Deployable*, MaximumDeployablesInFrame> list{};
        const int count = ReadPointers(game->m_DRIArray, list.data(), static_cast<int>(list.size()));
        if (count < 0) return;

        std::array<DeployableCursor, MaximumDeployablesInFrame> kept{};
        std::array<DeployableRecord, MaximumDeployablesInFrame> frame{};
        std::size_t size = 0;
        int lookups = 0;
        const auto now = static_cast<float>(poll.model.View().seconds);

        for (std::size_t i = 0; i < static_cast<std::size_t>(count); ++i) {
            const auto* info = list[i];
            DeployableCursor cursor{};
            if (i < deployableCount_ && deployables_[i].info.object == info) {
                cursor = deployables_[i];
            } else {
                for (std::size_t j = 0; j < deployableCount_; ++j) {
                    if (deployables_[j].info.object == info) cursor = deployables_[j];
                }
            }

            if (!cursor.info.object && (lookups++ >= MostLookedUpInFrame || !Know(cursor.info, info, deployableInfoClass))) continue;

            RawDeployable raw{};
            if (!ReadDeployable(info, cursor.info.index, raw)) continue;

            if (raw.lifespanSync != cursor.lifespanSync) {
                cursor.lifespanSync = raw.lifespanSync;
                cursor.endsAt = raw.lifespanSync > 0 ? now + raw.lifespanSync : 0.0f;
            }
            raw.record.endsAt = cursor.endsAt;

            PieceRecord piece{};
            if (raw.actor && (cursor.actor.object == raw.actor || (lookups++ < MostLookedUpInFrame && Know(cursor.actor, raw.actor, deployableClass))) && !ReadDeployablePlace(raw.actor, cursor.actor.index, startTime, raw.record, piece)) cursor.actor = {};

            raw.record.owner = SlotOfObject(poll, raw.owner);
            raw.record.team = TeamOfObject(poll.roster, raw.team);

            if (const auto* bag = static_cast<const ATgDeploy_BombQueenBombBag*>(cursor.actor.object); bag && cursor.bombs != DeployableCursor::Bombs::None) {
                if (cursor.bombs == DeployableCursor::Bombs::Unchecked) {
                    cursor.bombs = OfClass(bag, bombBagClass) ? DeployableCursor::Bombs::Waiting : DeployableCursor::Bombs::None;
                    const auto free = std::ranges::find_if(fires_, [](const FireCursor& fire) { return !fire.actor.object; });
                    if (piece.kind && free != fires_.end() && OfClass(bag, effectSpotsClass)) {
                        *free = {cursor.actor, raw.record.id, {}};
                        // What burns by now has lit up since the fire came.
                        RecordFire(poll, *free, piece.bornAt);
                    }
                }
                BombBagRecord bombs{};
                bombs.bag = raw.record.id;
                if (cursor.bombs == DeployableCursor::Bombs::Waiting && ReadBombBag(bag, cursor.actor.index, bombs)) {
                    poll.model.AddBombBag(bombs);
                    cursor.bombs = DeployableCursor::Bombs::None;
                }
            }

            if (piece.kind) {
                piece.id = raw.record.id;
                piece.owner = raw.record.owner;
                piece.team = raw.record.team;
                pieces[pieceCount++] = piece;
            }
            kept[size] = cursor;
            frame[size] = raw.record;
            ++size;
        }

        std::copy_n(kept.begin(), size, deployables_.begin());
        deployableCount_ = size;
        poll.model.SetDeployables(std::span<const DeployableRecord>(frame.data(), size));
    }

    void ExtraReads::RecordFire(const Poll& poll, FireCursor& fire, float at) {
        const auto add = [&](FireSpotRecord record) {
            record.at = at;
            record.fire = fire.id;
            poll.model.AddFireSpot(record);
        };
        if (!ReadFireSpots(static_cast<const ATgDeploy_EffectSpots*>(fire.actor.object), fire.actor.index, fire.heats, add)) fire = {};
    }

    void ExtraReads::RecordPets(const Poll& poll, const ATgRepInfo_Game* game, float startTime, std::array<PieceRecord, MaximumPiecesInFrame>& pieces, std::size_t& pieceCount) {
        constexpr int MostPawns = 64;
        std::array<const APawn*, MostPawns> list{};
        const int count = ReadPawnList(game, list.data(), MostPawns);

        std::array<PawnCursor, MostPawns> kept{};
        std::size_t keptCount = 0;
        std::size_t pets = 0;
        std::size_t foundCount = 0;
        std::array<Summon, MaximumPetsInFrame> foundSummons{};
        int lookups = 0;

        for (int i = 0; i < count; ++i) {
            const auto* pawn = list[static_cast<std::size_t>(i)];
            if (std::any_of(poll.roster.entries.begin(), poll.roster.entries.end(), [pawn](const RosterEntry& entry) { return entry.pawn == pawn; })) continue;

            PawnCursor cursor{};
            for (std::size_t j = 0; j < pawnCount_; ++j) {
                if (pawns_[j].pawn.object == pawn) cursor = pawns_[j];
            }

            if (!cursor.pawn.object) {
                if (lookups++ >= MostLookedUpInFrame || !Registered(pawn)) continue;
                cursor.pawn = {pawn, pawn->ObjectInternalInteger};
                cursor.kind = OfClass(pawn, petClass) || OfClass(pawn, guardianClass) ? PieceKind::Pet : OfClass(pawn, illusionPawnClass) ? PieceKind::IllusionPawn : OfClass(pawn, etherealClass) ? PieceKind::Ethereal : PieceKind::Empty;
            }
            kept[keptCount++] = cursor;
            if (cursor.kind == PieceKind::Empty || pets == MaximumPetsInFrame) continue;

            RawPet raw{};
            if (!ReadPet(static_cast<const ATgPawn*>(pawn), cursor.pawn.index, startTime, raw)) {
                --keptCount;
                continue;
            }

            raw.record.kind = static_cast<std::uint8_t>(cursor.kind);
            raw.record.owner = SlotOfObject(poll, raw.owner);
            if (raw.record.owner == NoStreamPlayer) raw.record.owner = SlotOfObject(poll, raw.cloneOf);
            raw.record.team = 0xff;

            int owner = 0;
            for (const auto& entry : poll.roster.entries) {
                if ((raw.owner && entry.pawn == raw.owner) || (raw.cloneOf && entry.info == raw.cloneOf)) {
                    raw.record.team = TeamOfObject(poll.roster, TaskForceOf(entry.info));
                    owner = entry.id;
                }
            }

            pieces[pieceCount++] = raw.record;
            ++pets;
            if (!owner) continue;

            Summon summon{cursor.pawn, owner, raw.record.bot, raw.record.id};
            const auto known = std::find_if(summons_.begin(), summons_.begin() + summonCount_, [&](const Summon& earlier) { return earlier.pawn.object == summon.pawn.object && earlier.pawn.index == summon.pawn.index; });
            if (known != summons_.begin() + summonCount_) {
                summon.lastFlash = known->lastFlash;
                summon.read = known->read;
                summon.fromStart = known->fromStart;
            } else {
                // Pet walks run every half second, so a summon born within 1s cannot have wrapped its flash ring yet.
                constexpr float JustBorn = 1.0f;
                summon.fromStart = static_cast<float>(poll.model.View().seconds) - raw.record.bornAt < JustBorn;
            }
            foundSummons[foundCount++] = summon;
        }

        std::copy_n(kept.begin(), keptCount, pawns_.begin());
        pawnCount_ = keptCount;
        std::copy_n(foundSummons.begin(), foundCount, summons_.begin());
        summonCount_ = foundCount;
    }

    void ExtraReads::RecordProjectiles(const Poll& poll, const APlayerController* controller) {
        if (!Know(controller_, controller, controllerClass)) {
            lastProjectile_ = NoProjectileYet;
            return;
        }

        const auto* ring = static_cast<const ATgPlayerController*>(controller);
        int newest = 0;
        int firstValid = 0;
        if (!ReadProjectileIndex(ring, controller_.index, &newest, &firstValid)) {
            controller_ = {};
            return;
        }

        if (newest >= 0 && lastProjectile_ != NoProjectileYet && newest >= lastProjectile_) {
            for (std::int64_t sequence = (std::max<std::int64_t>)({std::int64_t{lastProjectile_} + 1, std::int64_t{newest} - RingSize + 1, firstValid}); sequence <= newest; ++sequence) {
                ProjectileRecord record{};
                if (!ReadProjectile(ring, static_cast<int>(sequence % RingSize), record)) break;
                record.player = record.actorType == static_cast<std::uint8_t>(ECMTargetType::CMTT_Pawn) ? SlotOfPawnId(poll, record.actor) : NoStreamPlayer;
                poll.model.AddProjectile(record);
            }
        }

        lastProjectile_ = (std::max)(newest, NoProjectileYet);
    }

} // namespace MatchLedger::GameReads
