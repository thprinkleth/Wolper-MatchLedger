#include "Product/MatchLedgerRuntime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#include "Audio/MatchLedgerSoundCapture.h"
#include "Capture/MatchLedgerFireModes.h"
#include "Capture/MatchLedgerGameReads.h"
#include "Capture/MatchLedgerIdleCapture.h"
#include "Capture/MatchLedgerOwnCapture.h"
#include "Model/MatchLedgerAim.h"
#include "Model/MatchLedgerCombat.h"
#include "Product/MatchLedgerQuality.h"
#include "Storage/MatchLedgerArchive.h"
#include "Storage/MatchLedgerRecorder.h"
#include "Storage/MatchLedgerReports.h"
#include "Storage/MatchLedgerStorage.h"
#include "Support/MatchLedgerText.h"
#include "Ui/MatchLedgerUi.h"
#include "src/Game/ChampionNames.h"
#include "src/Game/GameContext.h"
#include "src/Game/LobbyUpdates.h"
#include "src/Game/MapNames.h"
#include "src/Platform/ReadableMemory.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Runtime {
    namespace {

        // All engine reads and the mutable model belong to the game thread; Present reads immutable snapshots.
        std::atomic<DWORD> ownerThread{0};
        std::atomic<bool> recording{true};
        std::atomic<int> gameHealFeedMode{1};
        std::atomic<std::shared_ptr<const Snapshot>> published, upcoming;
        Model model;

        // Capture-only player identity resolver; PRI addresses are tokens, never dereferenced outside capture.
        struct PlayerIdentity {
            int account = 0;
            int match = -1;
            std::uintptr_t pri = 0;
            int objectIndex = -1;
            int pawn = 0;
            bool named = false;
            bool teamed = false;
        };

        class PlayerIdentities {
        public:
            int Find(const PlayerIdentity& identity) const {
                if (!identity.named || !identity.teamed || !identity.pri || identity.objectIndex < 0) return 0;

                if (identity.account > 0) {
                    for (std::size_t i = 0; i < count_; ++i) {
                        if (entries_[i].identity.account == identity.account) return entries_[i].id;
                    }
                }

                const auto compatible = [&](const Entry& entry) { return identity.account <= 0 || entry.identity.account <= 0 || entry.identity.account == identity.account; };
                for (std::size_t i = 0; i < count_; ++i) {
                    const auto& entry = entries_[i];
                    const bool sameMatch = identity.match <= 0 || entry.identity.match <= 0 || entry.identity.match == identity.match;
                    if (compatible(entry) && sameMatch && entry.identity.pri == identity.pri && entry.identity.objectIndex == identity.objectIndex) return entry.id;
                }
                for (std::size_t i = 0; i < count_; ++i) {
                    const auto& entry = entries_[i];
                    if (compatible(entry) && identity.pawn > 0 && entry.identity.pawn == identity.pawn) return entry.id;
                }
                if (identity.match > 0) {
                    for (std::size_t i = 0; i < count_; ++i) {
                        const auto& entry = entries_[i];
                        if (compatible(entry) && entry.identity.match == identity.match) return entry.id;
                    }
                }
                return 0;
            }

            int Resolve(const PlayerIdentity& identity) {
                if (!identity.named || !identity.teamed || !identity.pri || identity.objectIndex < 0) return 0;

                const int known = Find(identity);
                if (known) {
                    for (std::size_t i = 0; i < count_; ++i) {
                        auto& entry = entries_[i];
                        if (entry.id != known) continue;
                        Bind(entry, identity);
                        return known;
                    }
                }

                if (identity.account <= 0 && identity.pawn <= 0) return 0;
                if (count_ == entries_.size()) return 0;

                auto& entry = entries_[count_++];
                entry.id = identity.account > 0 ? identity.account : nextLocal_--;
                Bind(entry, identity);
                return entry.id;
            }

        private:
            struct Entry {
                int id = 0;
                PlayerIdentity identity;
            };

            void Bind(Entry& entry, const PlayerIdentity& identity) {
                for (std::size_t i = 0; i < count_; ++i) {
                    auto& other = entries_[i];
                    if (&other == &entry) continue;
                    if (other.identity.pri == identity.pri && other.identity.objectIndex == identity.objectIndex) {
                        other.identity.pri = 0;
                        other.identity.objectIndex = -1;
                    }
                    if (identity.match > 0 && other.identity.match == identity.match) other.identity.match = -1;
                    if (identity.pawn > 0 && other.identity.pawn == identity.pawn) other.identity.pawn = 0;
                }

                if (identity.account > 0) entry.identity.account = identity.account;
                if (identity.match > 0) entry.identity.match = identity.match;
                entry.identity.pri = identity.pri;
                entry.identity.objectIndex = identity.objectIndex;
                if (identity.pawn > 0) entry.identity.pawn = identity.pawn;
                entry.identity.named = identity.named;
                entry.identity.teamed = identity.teamed;
            }

            std::array<Entry, MaximumPlayers> entries_{};
            std::size_t count_ = 0;
            int nextLocal_ = -1;
        };

        struct View {
            std::uintptr_t pawn = 0;
            int objectIndex = -1;
            int pawnId = 0;
            double time = 0.0;
            bool valid = false;
            AimVector origin;
            AimVector direction;
        };

        struct SlotEvent {
            std::int64_t sequence = -1;
            bool opens = false;
            double readAt = 0.0;
        };

        struct Shooter {
            int id = 0;
            AimTracker aim;
            View previous;
            float recoilAppliedAt = 0.0f;
            const ATgPawn* ringPawn = nullptr;
            int ringObject = -1;
            std::array<SlotEvent, EquipSlots> lastOfSlot{};

            void Reset(int playerId) {
                id = playerId;
                aim.Reset();
                previous = {};
                recoilAppliedAt = 0.0f;
                ringPawn = nullptr;
                ringObject = -1;
                lastOfSlot.fill({});
            }
        };

        struct TargetObservation {
            int id = 0;
            AimTarget target;
            int team = -1;
            std::uintptr_t pawn = 0;
            int objectIndex = -1;
            int pawnId = 0;
            double time = 0.0;
            bool alive = false;
        };

        struct CachedRosterMeta {
            int id = 0;
            const ATgRepInfo_Player* pri = nullptr;
            const wchar_t* nameData = nullptr;
            int nameCount = 0;
            const UClass* pawnClass = nullptr;
            ATgPawn* pawn = nullptr;
        };

        struct Watched {
            const ATgPawn* pawn = nullptr;
            int objectIndex = -1;
            int player = 0;
            int queueIndex = -1;
            bool own = false;
            bool aimKept = false;
            std::uint16_t yaw = 0;
            std::int16_t pitch = 0;
            std::int64_t aimTicks = 0;
            // The last tick that still read the kept aim.
            std::int64_t heldTicks = 0;
        };

        struct KeptAim {
            std::int64_t ticks;
            int player;
            std::uint16_t yaw;
            std::int16_t pitch;
        };

        struct QueueStep {
            std::int64_t ticks;
            int player;
            int queueIndex;
        };

        struct RecoilCurve {
            const UTgGameplayCurvesSet_RecoilVisual* key = nullptr;
            int objectIndex = -1;
            std::int16_t samples[RecoilCurveSamples]{};
        };

        struct RosterPass {
            std::array<Combat::Participant, MaximumPlayers> entries{};
            std::array<GameReads::RosterEntry, MaximumPlayers> rosterEntries{};
            std::array<Player*, MaximumPlayers> rosterPlayers{};
            // The entry's pawn is one the player possesses in place of their champion's, as Imani's dragon.
            std::array<bool, MaximumPlayers> avatars{};
            GameReads::PollRoster pollRoster;
            std::array<int, MaximumPlayers> seen{};
            std::size_t seenCount = 0;
            std::array<std::pair<int, int>, 8> teamScores{};
            std::size_t teamScoreCount = 0;
            std::size_t count = 0;
            ATgPawn* localPawn = nullptr;

            bool WasSeen(int id) const {
                return std::find(seen.begin(), seen.begin() + seenCount, id) != seen.begin() + seenCount;
            }
        };

        constexpr double RadiansPerRotationUnit = 6.28318530717958647692 / 65536.0;
        constexpr std::size_t MostKeptAims = 1024;
        constexpr std::size_t MostQueueSteps = 512;

        std::array<Shooter, MaximumPlayers> shooters{};
        std::size_t shooterCount = 0;
        std::array<TargetObservation, MaximumPlayers> previousTargets{};
        std::size_t previousTargetCount = 0;
        std::array<CachedRosterMeta, MaximumPlayers> cachedRosterMeta{};
        std::size_t cachedRosterMetaCount = 0;
        std::vector<RecoilCurve> recoilCurves;

        ReadableMemory::RegionCache memory;
        std::uintptr_t worldIdentity = 0;
        std::uintptr_t gameIdentity = 0;
        int gameObjectIndex = -1;
        double startTime = 0.0;
        double lastTime = 0.0;
        double timeLapseUntil = 0.0;
        int lastElapsed = 0;
        std::uint64_t nextSession = 0;
        ULONGLONG lastPoll = 0;
        ULONGLONG lastPublish = 0;
        ULONGLONG lastNames = 0;
        ULONGLONG resultDeadline = 0;
        POINT heldCursor{};
        std::atomic<HWND> gameWindow{nullptr};
        PlayerIdentities playerIdentities;
        GameReads::PawnPlayerTable pawnPlayers;
        bool inTick = false;
        bool needSession = true;

        int namedLoadout = 0;
        std::uintptr_t jumpPawn = 0;
        bool airborne = false;
        double groundZ = 0.0;
        double peakZ = 0.0;
        double lastJump = 0.0;

        std::array<Watched, MaximumPlayers> watched{};
        std::size_t watchedCount = 0;
        const AController* watchedController = nullptr;
        const AWorldInfo* watchedWorld = nullptr;
        std::vector<KeptAim> keptAims;
        std::vector<KeptAim> polledAims;
        std::vector<QueueStep> queueSteps;
        std::vector<QueueStep> polledSteps;
        OwnCapture ownCapture;
        IdleCapture idleCapture;

        GameReads::ExtraReads extraReads;
        SoundCapture::Filer soundFiler;

        using GameReads::ArrayView;
        using GameReads::ClassName;
        using GameReads::LiveAs;
        using GameReads::Registered;

        ClassName classClass{"Class"};
        ClassName pawnCharacterClass{"TgPawn_Character"};
        ClassName repInfoPlayerClass{"TgRepInfo_Player"};
        ClassName repInfoGameClass{"TgRepInfo_Game"};
        ClassName repInfoTaskForceClass{"TgRepInfo_TaskForce"};
        ClassName cylinderComponentClass{"CylinderComponent"};
        ClassName playerCameraClass{"TgPlayerCamera"};
        ClassName playerControllerClass{"PlayerController"};
        ClassName tgPlayerControllerClass{"TgPlayerController"};
        ClassName clientSettingsClass{"TgClientSettings"};
        ClassName deviceClass{"TgDevice"};
        ClassName deviceFireClass{"TgDeviceFire"};
        ClassName projSimulatedClass{"TgProj_Simulated"};
        ClassName worldInfoClass{"WorldInfo"};
        ClassName gameRepInfoClass{"GameReplicationInfo"};
        ClassName demoRecSpectatorClass{"TgDemoRecSpectator"};
        ClassName deployableClass{"TgDeployable"};

        static_assert(offsetof(ATgRepInfo_Player, r_Scores) == 0x630);
        static_assert(offsetof(FOnHealedParams, fHealthChange) == 0x98);
        static_assert(offsetof(ATgRepInfo_Game, r_Winner) == 0x3CC);
        static_assert(offsetof(ATgRepInfo_TaskForce, r_nScore) == 0x32C);
        static_assert(offsetof(ATgPawn, r_vFlashLocation) == 0x1A24);
        static_assert(offsetof(ATgPawn, r_vFlashRayDir) == 0x1BA4);
        static_assert(offsetof(ATgPawn, m_UnpackedRemoteViewPitch) == 0x2764);
        static_assert(offsetof(AActor, Physics) == 0xBC);
        static_assert(offsetof(ATgPawn, r_ReplicatedDeviceState) == 0x5FB);
        static_assert(offsetof(ATgPawn, m_ePosture) == 0x649);
        static_assert(offsetof(ATgPawn, r_CurrentPolymorph) == 0x665);
        static_assert(offsetof(ATgPawn, r_nProfileId) == 0x2820);
        static_assert(offsetof(ATgPawn, r_nSkinId) == 0x2828);
        static_assert(offsetof(ATgPawn, r_nWeaponSkinId) == 0x282C);
        static_assert(offsetof(ATgPawn, r_nMountSkinId) == 0x2830);
        static_assert(offsetof(ATgPawn, r_nDeathStampSkinId) == 0x2838);
        static_assert(offsetof(ATgPawn, r_nDeathCardId) == 0x283C);
        static_assert(offsetof(ATgDeployable, m_CollisionSettings) == 0x3D4);
        static_assert(std::extent_v<decltype(ATgPawn::r_ReplicatedDeviceState)> == EquipSlots);
        static_assert(static_cast<unsigned>(ETG_EQUIP_POINT::EQP_OFFHAND) == 2 && static_cast<unsigned>(ETG_EQUIP_POINT::EQP_OFFHAND01) == 3 && static_cast<unsigned>(ETG_EQUIP_POINT::EQP_OFFHAND02) == 4 && static_cast<unsigned>(ETG_EQUIP_POINT::EQP_ALT_FIRE) == 16);
        static_assert(static_cast<unsigned>(ETG_POSTURE::TG_POSTURE_MAX) <= TrackPostureMask + 1);
        static_assert(static_cast<unsigned>(ETG_POSTURE::TG_POSTURE_STASIS) == TrackPostureStasis && static_cast<unsigned>(ETG_POSTURE::TG_POSTURE_SCARED) == TrackPostureScared && static_cast<unsigned>(ETG_POSTURE::TG_POSTURE_STUNNED) == TrackPostureStunned && static_cast<unsigned>(ETG_POSTURE::TG_POSTURE_PULLED) == TrackPosturePulled && static_cast<unsigned>(ETG_POSTURE::TG_POSTURE_FEARLIFT) == TrackPostureFearLift);
        static_assert(static_cast<unsigned>(EPhysics::PHYS_MAX) <= TrackPhysicsMask + 1);
        static_assert(static_cast<unsigned>(EPolymorphType::Polymorph_MAX) <= TrackPolymorphMask + 1);
        static_assert(static_cast<unsigned>(ESCORE_TYPE::STYPE_DAMAGETAKEN) == 3);
        static_assert(static_cast<unsigned>(ESCORE_TYPE::STYPE_DEATHS) == 8);

        Shooter& GetShooter(int id) {
            for (std::size_t i = 0; i < shooterCount; ++i) {
                if (shooters[i].id == id) return shooters[i];
            }
            if (shooterCount < shooters.size()) {
                auto& entry = shooters[shooterCount++];
                entry.Reset(id);
                return entry;
            }
            return shooters.back();
        }

        const TargetObservation* FindTarget(const TargetObservation* list, std::size_t count, int id) {
            for (std::size_t i = 0; i < count; ++i) {
                if (list[i].id == id) return &list[i];
            }
            return nullptr;
        }

        CachedRosterMeta& GetCachedRosterMeta(int id) {
            for (std::size_t i = 0; i < cachedRosterMetaCount; ++i) {
                if (cachedRosterMeta[i].id == id) return cachedRosterMeta[i];
            }
            if (cachedRosterMetaCount < cachedRosterMeta.size()) {
                auto& entry = cachedRosterMeta[cachedRosterMetaCount++];
                entry = {id};
                return entry;
            }
            return cachedRosterMeta.back();
        }

        UFunction* FindObjectFunction(const UObject* object, const char* name) noexcept {
            __try {
                for (const auto* super = object ? static_cast<const UStruct*>(object->Class) : nullptr; super; super = static_cast<const UStruct*>(super->SuperField)) {
                    for (UField* field = super->Children; field; field = field->Next) {
                        if (GameReads::NameIs(field, name) && field->Class && GameReads::NameIs(field->Class, "Function")) return static_cast<UFunction*>(field);
                    }
                }
                return nullptr;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                return nullptr;
            }
        }

        std::string ObjectName(const UObject* object) {
            if (!Registered(object)) return {};
            const int index = object->Name.Index;
            const int count = GameReads::NameCount();
            if (index < 0 || index >= count) return {};

            char buf[128];
            if (!GameReads::ReadName(index, buf, sizeof(buf)) || !buf[0]) return {};
            return std::string(buf);
        }

        std::string ReadPlayerName(const FString& text) {
            ArrayView<wchar_t> view{};
            static_assert(sizeof(view) == sizeof(text));
            std::memcpy(&view, &text, sizeof(view));
            if (!view.data || view.count < 2 || view.count > 128 || view.capacity < view.count || !memory.IsReadable(view.data, view.count * sizeof(wchar_t))) return {};

            const auto* end = std::find(view.data, view.data + view.count, L'\0');
            if (end == view.data + view.count) return {};
            return Text::Utf8FromWide(view.data, static_cast<int>(end - view.data));
        }

        std::string Champion(ATgPawn* pawn) {
            auto* cls = pawn->Class;
            for (int i = 0; cls && i < 32; ++i) {
                if (!LiveAs(cls, classClass)) break;
                const auto name = ChampionNames::FromPawnClassName(ObjectName(cls));
                if (!name.empty()) return std::string(name);
                cls = static_cast<UClass*>(cls->SuperField);
            }
            return {};
        }

        std::string ReadMapName(AWorldInfo* world) {
            UObject* outer = world;
            std::string result;
            for (int i = 0; i < 12 && Registered(outer); ++i) {
                const auto name = ObjectName(outer);
                if (!name.empty()) result = name;
                outer = outer->Outer;
            }
            return result.empty() ? "Current match" : result;
        }

        // Of a live pawn: whether this game made up the body by itself, as a killcam mod does. It borrows a player's info for
        // as long as it is shown.
        bool StandIn(const ATgPawn* pawn) {
            return pawn->RemoteRole.GetValue() == ENetRole::ROLE_None;
        }

        // Of a live pawn.
        bool OfPlayer(const ATgPawn* pawn) {
            return !pawn->bDeleteMe && !pawn->r_CloneParentPRI && pawn->r_nPawnId > 0 && !StandIn(pawn);
        }

        bool PlayerPawn(ATgPawn* pawn) {
            return LiveAs(pawn, pawnCharacterClass) && OfPlayer(pawn);
        }

        PlayerIdentity Identity(ATgRepInfo_Player* pri, ATgPawn* pawn = nullptr) {
            auto* team = pri->r_TaskForce;
            return {pri->r_nPlayerId, pri->PlayerID, reinterpret_cast<std::uintptr_t>(pri), pri->ObjectInternalInteger, pawn ? pawn->r_nPawnId : 0, pri->PlayerName.IsValid(), LiveAs(team, repInfoTaskForceClass) && !team->bDeleteMe};
        }

        int TargetPlayer(AActor* target) {
            if (LiveAs(target, repInfoPlayerClass)) {
                auto* pri = static_cast<ATgRepInfo_Player*>(target);
                return !pri->bDeleteMe && !pri->bOnlySpectator ? playerIdentities.Find(Identity(pri)) : 0;
            }
            auto* pawn = static_cast<ATgPawn*>(target);
            if (!PlayerPawn(pawn)) return 0;
            auto* pri = static_cast<ATgRepInfo_Player*>(pawn->PlayerReplicationInfo);
            return LiveAs(pri, repInfoPlayerClass) && !pri->bDeleteMe && !pri->bOnlySpectator ? playerIdentities.Find(Identity(pri, pawn)) : 0;
        }

        bool ShieldTarget(AActor* target) {
            return LiveAs(target, deployableClass) && static_cast<ATgDeployable*>(target)->m_CollisionSettings.mCollisionMode.GetValue() == EAdvancedCollisionMode::ACM_Shield;
        }

        void Publish() {
            published.store(std::make_shared<const Snapshot>(model.View()), std::memory_order_release);
            lastPublish = GetTickCount64();
        }

        void Save() {
            if (Storage::WorthSaving(model.View())) Archive::Save(published.load(std::memory_order_acquire));
        }

        void PublishAim() {
            for (std::size_t i = 0; i < shooterCount; ++i) {
                model.SetAim(shooters[i].id, shooters[i].aim.Targets());
            }
        }

        void Finish(bool completed = false) {
            if (!model.View().active) return;
            PublishAim();
            completed = completed || model.View().winningTeam >= 0;
            model.Finish(static_cast<std::int64_t>(std::time(nullptr)), completed);
            Combat::Finish(model);
            Publish();
            Recorder::Finish(published.load(std::memory_order_acquire));
            resultDeadline = completed ? GetTickCount64() + 15000 : 0;
            Save();
            if (completed) Reports::MatchFinished(published);
        }

        int ReadWinner(AGameReplicationInfo* game) {
            auto* tg = static_cast<ATgRepInfo_Game*>(game);
            if (!LiveAs(tg, repInfoGameClass)) return -1;
            auto* winner = tg->r_Winner;
            return LiveAs(winner, repInfoTaskForceClass) && !winner->bDeleteMe ? winner->TeamIndex : -1;
        }

        bool Practice(AGameReplicationInfo* game) {
            auto* tg = static_cast<ATgRepInfo_Game*>(game);
            if (!LiveAs(tg, repInfoGameClass)) return false;
            const auto type = tg->r_GameType.GetValue();
            return type == ETG_GAME_TYPE::TGT_BATTLE_SHOOTINGRANGE || type == ETG_GAME_TYPE::TGT_CHAOS_SHOOTINGRANGE;
        }

        Calibration Calibrate(ATgPawn* pawn) {
            Calibration c;
            if (!pawn || !std::isfinite(pawn->Location.Z)) {
                jumpPawn = 0;
                airborne = false;
                return c;
            }
            if (jumpPawn != reinterpret_cast<std::uintptr_t>(pawn)) {
                jumpPawn = reinterpret_cast<std::uintptr_t>(pawn);
                airborne = false;
                groundZ = pawn->Location.Z;
                lastJump = 0.0;
            }

            const double z = pawn->Location.Z;
            if (pawn->Physics.GetValue() == EPhysics::PHYS_Falling) {
                if (!airborne) peakZ = z;
                airborne = true;
                peakZ = (std::max)(peakZ, z);
            } else {
                if (airborne && peakZ - groundZ > 5.0) lastJump = peakZ - groundZ;
                airborne = false;
                groundZ = z;
            }

            auto* cylinder = pawn->CylinderComponent;
            if (!LiveAs(cylinder, cylinderComponentClass)) return c;
            c.collisionHeight = cylinder->CollisionHeight * 2.0;
            c.collisionRadius = cylinder->CollisionRadius;
            c.eyeHeight = cylinder->CollisionHeight + pawn->BaseEyeHeight;
            c.groundSpeed = pawn->GroundSpeed;
            c.speed = std::hypot(pawn->Velocity.X, pawn->Velocity.Y);
            c.lastJump = lastJump;
            c.valid = c.collisionHeight > 0.0 && c.collisionHeight < 100000.0 && std::isfinite(c.collisionRadius) && std::isfinite(c.eyeHeight) && std::isfinite(c.groundSpeed) && std::isfinite(c.speed);
            return c;
        }

        std::uint32_t AnimationState(const ATgPawn* pawn) {
            const auto active = [pawn](std::size_t slot, std::uint32_t bit) { return pawn->r_ReplicatedDeviceState[slot].GetValue() != ETG_REP_DEVICE_STATE::RDS_INACTIVE ? bit : 0u; };
            const auto physics = pawn->Physics.GetValue();
            const std::uint32_t storedPhysics = physics == EPhysics::PHYS_Walking || physics == EPhysics::PHYS_Falling ? 0u : static_cast<std::uint32_t>(physics);
            return active(2, TrackActiveUltimate) | active(3, TrackActiveQ) | active(4, TrackActiveF) | active(16, TrackActiveAlt) | ((static_cast<std::uint32_t>(pawn->m_ePosture.GetValue()) & TrackPostureMask) << TrackPostureShift) | ((storedPhysics & TrackPhysicsMask) << TrackPhysicsShift) | ((static_cast<std::uint32_t>(pawn->r_CurrentPolymorph.GetValue()) & TrackPolymorphMask) << TrackPolymorphShift);
        }

        View ObserveView(ATgPawn* pawn, bool local, double time) {
            View result;
            if (!pawn || pawn->Health <= 0 || pawn->r_DeathInfo.bDead || (local && pawn != GameContext::LocalPawn)) return result;

            result.pawn = reinterpret_cast<std::uintptr_t>(pawn);
            result.objectIndex = pawn->ObjectInternalInteger;
            result.pawnId = pawn->r_nPawnId;
            result.time = time;
            const auto direction = [](double pitch, double yaw) { return AimVector{std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)}; };

            if (!local) {
                result.origin = {pawn->Location.X, pawn->Location.Y, pawn->Location.Z + pawn->BaseEyeHeight};
                result.direction = direction(pawn->m_UnpackedRemoteViewPitch * RadiansPerRotationUnit, pawn->Rotation.Yaw * RadiansPerRotationUnit);
                result.valid = std::isfinite(result.origin.x) && std::isfinite(result.origin.y) && std::isfinite(result.origin.z);
                return result;
            }

            auto* camera = GameContext::PlayerCamera;
            auto* controller = GameContext::LocalController;
            if (!LiveAs(camera, playerCameraClass) || !LiveAs(controller, playerControllerClass) || camera->bDeleteMe || camera->WorldInfo != pawn->WorldInfo || controller->WorldInfo != pawn->WorldInfo || camera->PCOwner != controller || controller->Pawn != pawn || camera->ViewTarget.Target != pawn || !std::isfinite(camera->CameraCache.TimeStamp) || std::abs(time - camera->CameraCache.TimeStamp) > 0.1) {
                return result;
            }

            const auto& view = camera->CameraCache.POV;
            result.origin = {view.Location.X, view.Location.Y, view.Location.Z};
            result.direction = direction(view.Rotation.Pitch * RadiansPerRotationUnit, view.Rotation.Yaw * RadiansPerRotationUnit);
            result.valid = std::isfinite(result.origin.x) && std::isfinite(result.origin.y) && std::isfinite(result.origin.z);
            return result;
        }

        int ViewPitch(ATgPawn* pawn, ATgPawn* localPawn) {
            auto* controller = GameContext::LocalController;
            if (pawn != localPawn || !LiveAs(controller, playerControllerClass) || controller->Pawn != pawn) return pawn->m_UnpackedRemoteViewPitch;
            return controller->Rotation.Pitch;
        }

        const RecoilCurve* CurveOf(UTgGameplayCurvesSet_RecoilVisual* curves) {
            int objectIndex = -1;
            if (!Registered(curves) || !GameReads::ReadObjectIndex(curves, &objectIndex)) return nullptr;

            static UFunction* getDistributionValue = nullptr;
            if (!getDistributionValue) getDistributionValue = FindObjectFunction(curves, "GetDistributionValue");
            if (!getDistributionValue) return nullptr;

            for (auto& existing : recoilCurves) {
                if (existing.key != curves) continue;
                if (existing.objectIndex == objectIndex) return &existing;
                if (!GameReads::SampleRecoilCurve(curves, getDistributionValue, existing.samples)) {
                    existing.objectIndex = -1;
                    return nullptr;
                }
                existing.objectIndex = objectIndex;
                return &existing;
            }

            if (recoilCurves.size() >= 128) return nullptr;
            if (recoilCurves.capacity() < 32) recoilCurves.reserve(32);

            RecoilCurve sampled{curves, objectIndex, {}};
            if (!GameReads::SampleRecoilCurve(curves, getDistributionValue, sampled.samples)) return nullptr;
            recoilCurves.push_back(sampled);
            return &recoilCurves.back();
        }

        void RecordRecoil(const ATgPawn* pawn, int player, Shooter& shooter, double time) {
            constexpr float DegreesPerRotationUnit = 360.0f / 65536.0f;
            GameReads::VisualRecoil kick;
            if (!GameReads::ReadVisualRecoil(pawn, kick) || kick.appliedAt == shooter.recoilAppliedAt) return;
            shooter.recoilAppliedAt = kick.appliedAt;

            const double age = time - kick.appliedAt;
            if (!kick.curves || !(kick.length > 0.0f) || !(age >= 0.0 && age < kick.length)) return;
            const auto* curve = CurveOf(kick.curves);
            if (!curve) return;

            RecoilRecord record{static_cast<float>(model.View().seconds - age), kick.length, kick.turn.Pitch * DegreesPerRotationUnit, kick.turn.Yaw * DegreesPerRotationUnit, {}};
            std::copy(std::begin(curve->samples), std::end(curve->samples), record.curve);
            model.AddRecoil(player, record);
        }

        void RecordPellets(const ATgPawn* pawn, int player, double at, const FVector& start, std::uint32_t packed, unsigned equip) {
            PelletRecord volley{};
            if (!GameReads::ReadFireMulti(pawn, volley)) return;
            volley.at = static_cast<float>(at);
            volley.x = start.X;
            volley.y = start.Y;
            volley.z = start.Z;
            volley.count = static_cast<std::uint8_t>((std::min)(packed >> 24, static_cast<std::uint32_t>(MostPellets)));
            volley.slot = static_cast<std::uint8_t>(equip);
            if (volley.count) model.AddPellets(player, volley);
        }

        bool SameView(const View& current, const View& previous) {
            return current.pawn && current.pawn == previous.pawn && current.objectIndex == previous.objectIndex && current.pawnId == previous.pawnId && current.time > previous.time && current.time - previous.time <= 0.1;
        }

        bool NearbyView(const View& current, const View& previous) {
            if (!current.valid || !previous.valid) return false;
            return std::hypot(current.origin.x - previous.origin.x, current.origin.y - previous.origin.y, current.origin.z - previous.origin.z) <= 200.0;
        }

        bool SameTarget(const TargetObservation& a, const TargetObservation& b) {
            return a.pawn == b.pawn && a.objectIndex == b.objectIndex && a.pawnId == b.pawnId;
        }

        AimTarget TargetAt(const TargetObservation& current, double time) {
            const auto* previous = FindTarget(previousTargets.data(), previousTargetCount, current.target.player);
            if (!current.alive || !previous || !SameTarget(*previous, current)) return current.target;
            const double interval = current.time - previous->time;
            if (interval <= 0.0 || interval > 0.1) return current.target;
            return InterpolateAimTarget(previous->target, current.target, (time - previous->time) / interval);
        }

        UTgDeviceFire* PrimaryFireMode(ATgDevice* device, int deviceId, unsigned mode) {
            if (mode >= 16 || deviceId <= 0 || !LiveAs(device, deviceClass) || device->bDeleteMe || device->r_nDeviceId != deviceId) return nullptr;
            ArrayView<UTgDeviceFire*> modes{};
            std::memcpy(&modes, &device->m_FireMode, sizeof(modes));
            if (!modes.data || modes.count <= static_cast<int>(mode) || modes.count > 16 || modes.capacity < modes.count || !memory.IsReadable(modes.data, modes.count * sizeof(*modes.data))) return nullptr;
            auto* fire = modes.data[mode];
            return LiveAs(fire, deviceFireClass) ? fire : nullptr;
        }

        bool RepeatedFire(ATgPawn* pawn, std::int64_t earlier, std::int64_t sequence, bool earlierOpens, double readSpan, int device) {
            const auto a = static_cast<std::size_t>(earlier % RingSize);
            const auto b = static_cast<std::size_t>(sequence % RingSize);
            const auto packed = static_cast<std::uint32_t>(pawn->r_nFlashEvent[b]);
            if (static_cast<EventCode>((packed >> 16) & 0xffu) != EventCode::Fire || pawn->r_nFlashEvent[a] != pawn->r_nFlashEvent[b]) return false;

            const float refire = pawn->r_vFlashRefireTime[b];
            if (pawn->r_nFlashFireInfo[a] != pawn->r_nFlashFireInfo[b] || pawn->r_vFlashRefireTime[a] != refire || !(refire > readSpan) || (!earlierOpens && !(refire > LongestFlashRead))) return false;

            const auto metadata = FireModes::Read(memory, pawn, static_cast<int>(packed & 0xffu), device, static_cast<int>((packed >> 8) & 0xffu));
            return !(metadata.valid && metadata.type == static_cast<int>(EWeaponFireType::EWFT_InstantHit));
        }

        Position ShotEnd(const GameReads::RingEntry& ring, bool multi, float range) {
            constexpr float TypicalRange = 4800.0f;
            const auto& location = ring.location;
            if (!multi) return {location.X, location.Y, location.Z};

            const auto& aim = ring.direction;
            const double reach = (range > 0.0f ? range : TypicalRange) / std::hypot(aim.X, aim.Y, aim.Z);
            return {location.X + aim.X * reach, location.Y + aim.Y * reach, location.Z + aim.Z * reach};
        }

        bool ProjectileAim(ATgPawn* pawn, ATgDevice* device, UTgDeviceFire* fire, double previousTime, double time, AimShot& shot, double& geometryTime) {
            if (!fire || device->m_CachedFireRequestId <= 0) return false;
            ArrayView<ATgProjectile*> projectiles{};
            std::memcpy(&projectiles, &device->m_FiredProjectiles, sizeof(projectiles));
            if (!projectiles.data || projectiles.count <= 0 || projectiles.count > 128 || projectiles.capacity < projectiles.count || !memory.IsReadable(projectiles.data, projectiles.count * sizeof(*projectiles.data))) return false;

            AimVector origin{};
            AimVector direction{};
            double creationSum = 0.0;
            unsigned count = 0;

            for (int i = 0; i < projectiles.count; ++i) {
                auto* projectile = static_cast<ATgProj_Simulated*>(projectiles.data[i]);
                if (!LiveAs(projectile, projSimulatedClass) || projectile->bDeleteMe || projectile->WorldInfo != pawn->WorldInfo || (projectile->Instigator != pawn && projectile->r_Owner != pawn) || projectile->m_OwnerFireMode != fire || projectile->m_nClientFireRequestId != device->m_CachedFireRequestId) continue;

                const double created = projectile->CreationTime;
                if (!std::isfinite(created) || created < previousTime - 0.05 || created > time + 0.05) continue;

                const auto start = projectile->r_vSpawnLocation;
                const auto velocity = projectile->m_vSpawnVelocity;
                const double speed = std::hypot(velocity.X, velocity.Y, velocity.Z);
                if (!std::isfinite(start.X) || !std::isfinite(start.Y) || !std::isfinite(start.Z) || !std::isfinite(speed) || speed < 1.0) continue;

                origin.x += start.X;
                origin.y += start.Y;
                origin.z += start.Z;
                direction.x += velocity.X / speed;
                direction.y += velocity.Y / speed;
                direction.z += velocity.Z / speed;
                creationSum += created;
                ++count;
            }
            if (!count) return false;

            shot.origin = {origin.x / count, origin.y / count, origin.z / count};
            shot.direction = direction;
            geometryTime = std::clamp(creationSum / count, previousTime, time);
            return true;
        }

        std::int64_t Ticks() {
            LARGE_INTEGER ticks{};
            QueryPerformanceCounter(&ticks);
            return ticks.QuadPart;
        }

        const std::int64_t ticksPerSecond = [] {
            LARGE_INTEGER frequency{};
            QueryPerformanceFrequency(&frequency);
            return frequency.QuadPart;
        }();

        void Watch() {
            if (!watchedCount) return;
            if (!Registered(watchedWorld)) {
                watchedCount = 0;
                return;
            }

            const std::int64_t now = Ticks();
            const std::int64_t shortestStep = ticksPerSecond / 250;
            // Playback turns the recording player's own view across at most this long between two kept aims, so a
            // longer stillness is kept with its end, where the turn after it started.
            const std::int64_t longestOwnTurn = ticksPerSecond / 30;
            const AController* controller = Registered(watchedController) ? watchedController : nullptr;
            std::optional<OwnCapture::Turn> ownAim;

            for (std::size_t index = 0; index < watchedCount; ++index) {
                auto& entry = watched[index];
                GameReads::FastReading reading;
                if (!GameReads::ReadFast(entry.pawn, entry.objectIndex, entry.own, controller, reading)) continue;
                if (entry.own && reading.aimed) ownAim = {reading.yaw, reading.pitch};

                if (reading.queueIndex != entry.queueIndex) {
                    entry.queueIndex = reading.queueIndex;
                    if (queueSteps.size() < MostQueueSteps) queueSteps.push_back({now, entry.player, reading.queueIndex});
                }
                if (!reading.aimed) continue;

                const auto yaw = static_cast<std::uint16_t>(reading.yaw & 0xffff);
                const auto pitch = static_cast<std::int16_t>(reading.pitch & 0xffff);
                if (entry.aimKept && yaw == entry.yaw && pitch == entry.pitch) {
                    entry.heldTicks = now;
                    continue;
                }
                if (entry.aimKept && now - entry.aimTicks < shortestStep) continue;
                if (keptAims.size() + 2 > MostKeptAims) continue;

                if (entry.own && entry.aimKept && entry.heldTicks - entry.aimTicks > longestOwnTurn) keptAims.push_back({entry.heldTicks, entry.player, entry.yaw, entry.pitch});
                entry.aimKept = true;
                entry.yaw = yaw;
                entry.pitch = pitch;
                entry.aimTicks = now;
                entry.heldTicks = now;
                keptAims.push_back({now, entry.player, yaw, pitch});
            }
            ownCapture.Watch(static_cast<double>(now) / static_cast<double>(ticksPerSecond), ownAim ? &*ownAim : nullptr);
        }

        void LateResult(AGameReplicationInfo* game) {
            if (!resultDeadline || GetTickCount64() > resultDeadline) {
                resultDeadline = 0;
                return;
            }
            if (!model.SetOutcome(ReadWinner(game), {})) return;
            Publish();
            Save();
        }

        bool SoundsHooked() {
            static const bool hooked = SoundCapture::Install(SoundCapture::GameTargets());
            return hooked;
        }

        void BeginSession(AWorldInfo* world, AGameReplicationInfo* game, double time, bool replay, std::size_t& watchedBeforeCount) {
            Finish();
            const std::uint64_t session = ++nextSession;
            const auto startedAt = static_cast<std::int64_t>(std::time(nullptr));
            const auto keeping = replay ? Keeping::Watching : recording.load(std::memory_order_relaxed) ? Keeping::Recording : Keeping::Stats;
            model.Begin(session, ReadMapName(world), replay, game->ElapsedTime, replay ? std::string{} : Storage::SaveFileName(session, startedAt), keeping);
            if (keeping == Keeping::Recording) Recorder::Begin(model.View().streams, session, startedAt, model.View().streamsFile, published);

            Archive::Refresh();
            Combat::Begin(model.View());
            shooterCount = 0;
            previousTargetCount = 0;
            cachedRosterMetaCount = 0;
            recoilCurves.clear();
            recoilCurves.reserve(32);
            watchedBeforeCount = 0;
            keptAims.clear();
            keptAims.reserve(MostKeptAims);
            polledAims.clear();
            polledAims.reserve(MostKeptAims);
            queueSteps.clear();
            queueSteps.reserve(MostQueueSteps);
            polledSteps.clear();
            polledSteps.reserve(MostQueueSteps);
            ownCapture.Reset();
            idleCapture.Reset();
            needSession = false;
            startTime = time;
            timeLapseUntil = 0.0;
            lastNames = 0;
            lastPublish = 0;
            playerIdentities = {};
            pawnPlayers.Clear();
            jumpPawn = 0;
            namedLoadout = 0;
            extraReads.Reset();
            soundFiler.Reset();
            SoundCapture::Take();
        }

        // The game replicates nobody's loadout name, but its HUD shows the own one.
        void NameLoadout(const UUIGameMoviePlayer* movie, const RosterPass& roster) {
            static GameReads::ClassName cardScene{"UIHudCards"};
            int loadout = 0;
            auto* label = GameReads::ReadLoadoutLabel(movie, cardScene, loadout);
            if (loadout == namedLoadout || !Registered(label)) return;

            static UFunction* getText = nullptr;
            if (!getText) getText = FindObjectFunction(label, "GetText");
            // The game's allocator made the text, so it can't be freed here.
            UGFxObject_GetText_Params params{};
            if (!getText || !GameReads::ReadLabel(label, getText, params)) return;

            const auto name = ReadPlayerName(params.ReturnValue);
            if (name.empty()) return;
            namedLoadout = loadout;
            for (std::size_t i = 0; i < roster.count; ++i) {
                if (roster.rosterPlayers[i]->local) roster.rosterPlayers[i]->loadoutName = name;
            }
        }

        // The body a player still has while a stand-in is in its place in their info, as the poll before found it.
        ATgPawn* OwnBody(const ATgRepInfo_Player* pri) {
            for (const auto& meta : std::span(cachedRosterMeta.data(), cachedRosterMetaCount)) {
                if (PlayerPawn(meta.pawn) && meta.pawn->PlayerReplicationInfo == pri) return meta.pawn;
            }
            return nullptr;
        }

        int PlaceInTeam(const ATgRepInfo_TaskForce* team, const ATgRepInfo_Player* pri) {
            static_assert(offsetof(ATgRepInfo_TaskForce, m_TeamPlayers) == 0x2D4 && offsetof(FTGTEAM_ENTRY, pPrep) == 0x2C && sizeof(FTGTEAM_ENTRY) == 0x34);
            ArrayView<FTGTEAM_ENTRY> entries{};
            std::memcpy(&entries, &team->m_TeamPlayers, sizeof(entries));
            if (!entries.data || entries.count <= 0 || entries.count > static_cast<int>(MaximumPlayers) || entries.capacity < entries.count || !memory.IsReadable(entries.data, entries.count * sizeof(*entries.data))) return 0;

            for (int place = 0; place < entries.count; ++place)
                if (entries.data[place].pPrep == pri) return place + 1;
            return 0;
        }

        // Nothing while the game's list can't be read.
        std::optional<std::span<APlayerReplicationInfo* const>> Roster(const AGameReplicationInfo* game) {
            ArrayView<APlayerReplicationInfo*> roster{};
            std::memcpy(&roster, &game->PRIArray, sizeof(roster));
            if (roster.count < 0 || roster.count > static_cast<int>(MaximumPlayers) || roster.capacity < roster.count || (roster.count && !memory.IsReadable(roster.data, roster.count * sizeof(*roster.data)))) return std::nullopt;
            return std::span<APlayerReplicationInfo* const>(roster.data, static_cast<std::size_t>(roster.count));
        }

        // The player's info where it is of someone taking part, else null.
        ATgRepInfo_Player* Participant(APlayerReplicationInfo* info) {
            auto* pri = static_cast<ATgRepInfo_Player*>(info);
            return LiveAs(pri, repInfoPlayerClass) && !pri->bDeleteMe && !pri->bOnlySpectator && GameContext::TakesPart(*pri) ? pri : nullptr;
        }

        bool CollectRoster(AGameReplicationInfo* game, bool namesDue, RosterPass& out) {
            const auto infos = Roster(game);
            if (!infos) return false;

            for (auto* info : *infos) {
                auto* pri = Participant(info);
                if (!pri) continue;

                auto* pawn = pri->r_PawnOwner;
                if (!LiveAs(pawn, pawnCharacterClass)) {
                    pawn = nullptr;
                } else if (StandIn(pawn)) {
                    pawn = OwnBody(pri);
                } else if (!OfPlayer(pawn) || pawn->PlayerReplicationInfo != pri) {
                    pawn = nullptr;
                }

                const int id = playerIdentities.Resolve(Identity(pri, pawn));
                if (!id || out.WasSeen(id)) continue;
                out.seen[out.seenCount++] = id;

                auto* player = model.Upsert(id);
                if (!player) continue;
                if (pawn) pawnPlayers.Set(pawn->r_nPawnId, player->id);

                auto& meta = GetCachedRosterMeta(id);
                const bool newPawn = meta.pawn != pawn;
                meta.pawn = pawn;
                if (namesDue || player->name.empty()) {
                    ArrayView<wchar_t> nameView{};
                    std::memcpy(&nameView, &pri->PlayerName, sizeof(nameView));
                    if (player->name.empty() || meta.pri != pri || meta.nameData != nameView.data || meta.nameCount != nameView.count) {
                        const auto name = ReadPlayerName(pri->PlayerName);
                        if (!name.empty()) {
                            player->name = name;
                            meta.pri = pri;
                            meta.nameData = nameView.data;
                            meta.nameCount = nameView.count;
                        }
                        if (player->name.empty()) player->name = std::string(pri->bBot ? "Bot " : "Player ") + std::to_string(id < 0 ? -id : id);
                    }
                }

                if (namesDue && pri->r_nPlayerId > 0) {
                    if (const auto member = LobbyUpdates::Details(pri->r_nPlayerId)) player->queueGroup = member->groupId;
                }

                // The pawn they control isn't their own while they possess another, as Imani her dragon.
                static_assert(offsetof(ATgRepInfo_Player, r_nPawnId) == 0x0484 && offsetof(ATgRepInfo_Player, r_nControlledPawnId) == 0x0488);
                const bool avatar = pawn && pri->r_nPawnId > 0 && pri->r_nControlledPawnId != pri->r_nPawnId && pawn->r_nPawnId == pri->r_nControlledPawnId;

                if (pawn && !avatar && (namesDue || player->champion.empty())) {
                    if (player->champion.empty() || meta.pawnClass != pawn->Class) {
                        auto champion = Champion(pawn);
                        if (!champion.empty()) {
                            player->champion = std::move(champion);
                            meta.pawnClass = pawn->Class;
                        }
                    }
                }

                if (pawn && !avatar && player->eyeHeight <= 0.0 && std::isfinite(pawn->BaseEyeHeight) && pawn->BaseEyeHeight > 0.0f) player->eyeHeight = pawn->BaseEyeHeight;

                const bool lookRead = pawn && !avatar && (namesDue || newPawn || player->profile <= 0) && pawn->r_nProfileId > 0 && pawn->r_nSkinId >= 0 && pawn->r_nWeaponSkinId >= 0 && pawn->r_nMountSkinId >= 0;
                if (lookRead && (player->profile != pawn->r_nProfileId || player->skin != pawn->r_nSkinId || player->weaponSkin != pawn->r_nWeaponSkinId || player->mountSkin != pawn->r_nMountSkinId)) {
                    if (player->profile > 0 && player->profile != pawn->r_nProfileId && Practice(game)) needSession = true;
                    player->profile = pawn->r_nProfileId;
                    player->skin = pawn->r_nSkinId;
                    player->weaponSkin = pawn->r_nWeaponSkinId;
                    player->mountSkin = pawn->r_nMountSkinId;
                }

                if (lookRead && pawn->r_nDeathStampSkinId > 0) player->deathStamp = pawn->r_nDeathStampSkinId;
                if (lookRead && pawn->r_nDeathCardId > 0) player->deathCard = pawn->r_nDeathCardId;
                static_assert(offsetof(ATgRepInfo_Player, r_eVoicePref) == 0x1028);
                if (namesDue) {
                    if (pri->r_nEquippedTitleId > 0) player->title = pri->r_nEquippedTitleId;
                    if (pri->r_nLevel > 0) player->level = pri->r_nLevel;
                    if (pri->r_eVoicePref.A > 0) player->voicePref = pri->r_eVoicePref.A;
                }

                auto* team = pri->r_TaskForce;
                if (LiveAs(team, repInfoTaskForceClass) && !team->bDeleteMe) {
                    // Only once, as those who leave at the end of a match move the others up.
                    if (!player->teamPlace || player->team != team->TeamIndex) player->teamPlace = PlaceInTeam(team, pri);
                    player->team = team->TeamIndex;
                    if (player->team >= 0) {
                        const int clampedScore = (std::max)(0, team->r_nScore);
                        bool updatedScore = false;
                        for (std::size_t ts = 0; ts < out.teamScoreCount; ++ts) {
                            if (out.teamScores[ts].first == player->team) {
                                out.teamScores[ts].second = clampedScore;
                                updatedScore = true;
                                break;
                            }
                        }
                        if (!updatedScore && out.teamScoreCount < out.teamScores.size()) out.teamScores[out.teamScoreCount++] = {player->team, clampedScore};
                    }
                    const std::size_t free = !out.pollRoster.teams[0] ? 0 : !out.pollRoster.teams[1] ? 1 : 2;
                    if (free < 2 && team != out.pollRoster.teams[0]) {
                        out.pollRoster.teams[free] = team;
                        out.pollRoster.teamIndexes[free] = player->team;
                    }
                }

                player->local = pri == GameContext::ReplicationInfo;
                const auto score = [pri](ESCORE_TYPE type) { return (std::max)(0, pri->r_Scores[static_cast<unsigned>(type)]); };
                player->scores = {score(ESCORE_TYPE::STYPE_PLAYER_DMG), score(ESCORE_TYPE::STYPE_HEALING), score(ESCORE_TYPE::STYPE_DMG_MITIGATED), score(ESCORE_TYPE::STYPE_KILLS), score(ESCORE_TYPE::STYPE_DEATHS), score(ESCORE_TYPE::STYPE_ASSISTS), score(ESCORE_TYPE::STYPE_DAMAGETAKEN), score(ESCORE_TYPE::STYPE_OBJ_ASSISTS), score(ESCORE_TYPE::STYPE_KILLS_SOLO)};
                static_assert(std::extent_v<decltype(pri->r_Scores)> == ScoreSlots);
                std::copy(std::begin(pri->r_Scores), std::end(pri->r_Scores), player->rawScores.begin());

                if (player->local && pawn) out.localPawn = pawn;
                out.rosterPlayers[out.count] = player;
                out.avatars[out.count] = avatar;
                out.rosterEntries[out.count] = {pawn, pri, player->id};
                out.entries[out.count++] = {pawn, player->id, pri};

                if (model.InfoReadDue(player->id)) {
                    InfoReading info;
                    if (GameReads::ReadInfo(pri, info)) model.SetInfoReading(player->id, info);
                }
                ChargesRecord charges{};
                if (model.KeepsStreams() && GameReads::ReadCharges(pri, charges)) model.SetCharges(player->id, charges);
            }
            return true;
        }

        std::size_t ObserveTargets(const RosterPass& roster, AWorldInfo* world, double time, std::array<TargetObservation, MaximumPlayers>& currentTargets) {
            std::size_t currentTargetCount = 0;
            for (std::size_t i = 0; i < roster.count; ++i) {
                const auto& entry = roster.entries[i];
                auto* pawn = entry.pawn;
                const auto& player = *roster.rosterPlayers[i];
                if (!pawn || player.team < 0 || pawn->WorldInfo != world) continue;

                TargetObservation observed{entry.id, {}, player.team, reinterpret_cast<std::uintptr_t>(pawn), pawn->ObjectInternalInteger, pawn->r_nPawnId, time, pawn->Health > 0 && !pawn->r_DeathInfo.bDead};
                if (!observed.alive) {
                    const auto* previous = FindTarget(previousTargets.data(), previousTargetCount, entry.id);
                    if (previous && SameTarget(*previous, observed) && time >= previous->time && time - previous->time <= 0.1) {
                        observed.target = previous->target;
                        currentTargets[currentTargetCount++] = observed;
                    }
                    continue;
                }
                if (!player.local && (pawn->bHidden || pawn->c_bHiddenDueToStealth || pawn->c_bHiddenDueToObscuringDeployable)) continue;

                auto* cylinder = pawn->CylinderComponent;
                if (!LiveAs(cylinder, cylinderComponentClass)) continue;
                const auto& bounds = cylinder->Bounds;
                observed.target = {entry.id, {bounds.Origin.X, bounds.Origin.Y, bounds.Origin.Z}, (std::max)(bounds.BoxExtent.X, bounds.BoxExtent.Y), bounds.BoxExtent.Z};
                currentTargets[currentTargetCount++] = observed;
            }

            for (std::size_t i = 0; i < previousTargetCount; ++i) {
                const auto& previous = previousTargets[i];
                const auto* current = FindTarget(currentTargets.data(), currentTargetCount, previous.id);
                if (!current || !SameTarget(previous, *current) || time < previous.time || time - previous.time > 0.1) {
                    for (std::size_t s = 0; s < shooterCount; ++s) {
                        shooters[s].aim.BreakTarget(previous.id);
                    }
                }
            }
            return currentTargetCount;
        }

        template<class ArrivalFn>
        std::size_t ProcessPlayerRing(ATgPawn* pawn, Player& player, const Sample& sample, const ReadRange& range, std::uint64_t baselinesBefore, std::uint64_t droppedBefore, bool local, double time, double sinceLastPoll, double polled, std::span<const TargetObservation> currentTargets, ArrivalFn&& arrival) {
            auto& shooter = GetShooter(sample.player);
            if (model.KeepsStreams()) RecordRecoil(pawn, sample.player, shooter, time);

            const auto view = ObserveView(pawn, local, time);
            const bool aimContinuous = player.team >= 0 && SameView(view, shooter.previous) && baselinesBefore == player.baselines && droppedBefore == player.dropped && !(range.changedDevices & 2);
            const bool nearbyView = NearbyView(view, shooter.previous);
            if (!aimContinuous) shooter.aim.Break();

            unsigned primaryFires = 0;
            unsigned firesRead = 0;
            std::int64_t newestMulti = -1;
            const std::size_t count = static_cast<std::size_t>(range.last - range.first + 1);
            std::array<bool, RingSize> repeats{};

            const bool ringContinuous = shooter.ringPawn == pawn && shooter.ringObject == pawn->ObjectInternalInteger && baselinesBefore == player.baselines && droppedBefore == player.dropped;
            if (!ringContinuous) shooter.lastOfSlot.fill({});
            shooter.ringPawn = pawn;
            shooter.ringObject = pawn->ObjectInternalInteger;

            auto& lastOfSlot = shooter.lastOfSlot;
            for (auto& last : lastOfSlot) {
                if (last.sequence >= 0 && (last.sequence >= range.first || range.last - last.sequence >= RingSize)) last = {};
            }

            for (auto sequence = range.first; sequence <= range.last; ++sequence) {
                const auto packed = static_cast<std::uint32_t>(pawn->r_nFlashEvent[sequence % RingSize]);
                const auto code = static_cast<EventCode>((packed >> 16) & 0xffu);
                const unsigned equip = packed & 0xffu;
                if (equip >= EquipSlots) continue;

                auto& last = lastOfSlot[equip];
                const auto earlier = last.sequence;
                const double span = earlier >= range.first ? sinceLastPoll : time - last.readAt + sinceLastPoll;
                const bool repeat = earlier >= 0 && RepeatedFire(pawn, earlier, sequence, last.opens, span, (range.changedDevices & (std::uint64_t{1} << equip)) ? 0 : sample.devices[equip]);
                repeats[static_cast<std::size_t>(sequence - range.first)] = repeat;
                last.opens = earlier >= 0 && static_cast<EventCode>((static_cast<std::uint32_t>(pawn->r_nFlashEvent[earlier % RingSize]) >> 16) & 0xffu) == EventCode::Start;
                last.sequence = sequence;
                last.readAt = time;
                if (equip == 1 && !repeat && (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti)) ++primaryFires;
                if (code == EventCode::FireMulti) newestMulti = sequence;
            }

            const double ringEventCount = static_cast<double>(count);
            for (auto sequence = range.first; sequence <= range.last; ++sequence) {
                const auto slot = static_cast<std::size_t>(sequence % RingSize);
                Event event;
                event.packed = static_cast<std::uint32_t>(pawn->r_nFlashEvent[slot]);
                const auto code = static_cast<EventCode>((event.packed >> 16) & 0xffu);

                GameReads::RingEntry ring;
                GameReads::ReadRingEntry(pawn, slot, ring);
                const auto arrived = arrival(sample.player, sequence);
                event.at = (std::max)(0.0, arrived ? *arrived : model.View().seconds - polled * (1.0 - (static_cast<double>(sequence - range.first) + 0.5) / ringEventCount));
                event.value = ring.refire;
                event.info = static_cast<std::uint32_t>(ring.info);
                event.where = code == EventCode::Healed ? sample.position : Position{ring.location.X, ring.location.Y, ring.location.Z};

                if (code == EventCode::Hit || code == EventCode::KillOrAssist) {
                    event.targetPlayer = TargetPlayer(pawn->r_pFlashTarget[slot]);
                    event.amount = pawn->r_vFlashRefireTime[slot];
                    event.shield = code == EventCode::Hit && !event.targetPlayer && ShieldTarget(pawn->r_pFlashTarget[slot]);
                } else if (code == EventCode::Start) {
                    // FlashStartFire keeps the ability's target, the ally a targeted heal is cast on.
                    event.targetPlayer = TargetPlayer(pawn->r_pFlashTarget[slot]);
                } else if (code == EventCode::Healed) {
                    const auto& payload = pawn->r_vFlashLocation[slot];
                    event.amount = payload.X;
                    event.requested = payload.Y;
                    if (std::isfinite(payload.Z) && payload.Z > 0.0f && payload.Z < 16777216.0f && std::floor(payload.Z) == payload.Z) {
                        const int healer = static_cast<int>(payload.Z);
                        event.targetPlayer = pawnPlayers.Find(healer);
                        if (const auto* summon = event.targetPlayer ? nullptr : extraReads.FindSummon(healer)) {
                            event.targetPlayer = summon->owner;
                            event.healerBot = summon->bot;
                        }
                    }
                }

                const unsigned equip = event.packed & 0xffu;
                if (equip < EquipSlots && !(range.changedDevices & (std::uint64_t{1} << equip))) event.device = sample.devices[equip];
                event.repeat = repeats[static_cast<std::size_t>(sequence - range.first)];

                if (equip == 1 && !event.repeat) {
                    const auto mode = (event.packed >> 8) & 0xffu;
                    const auto info = static_cast<unsigned>(pawn->r_nFlashFireInfo[slot]);
                    if (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti) {
                        const bool nativeRay = code == EventCode::FireMulti;
                        const auto metadata = FireModes::Read(memory, pawn, 1, event.device, static_cast<int>(mode));
                        const bool instant = metadata.valid && metadata.type == static_cast<int>(EWeaponFireType::EWFT_InstantHit);
                        auto projectiles = static_cast<unsigned>(std::clamp(metadata.shotsPerFire, 1, 64));
                        if (nativeRay) projectiles = (std::max)(projectiles, std::clamp(event.packed >> 24, 1u, 64u));
                        ++firesRead;

                        if (event.device > 0) {
                            if (metadata.valid) ++(instant ? player.instantShots : player.projectileShots);
                            const double firedAt = arrived ? *arrived : model.View().seconds - polled * (1.0 - (firesRead - 0.5) / primaryFires);
                            model.AddPrimaryVolley(sample.player, (std::max)(0.0, firedAt), projectiles, instant);
                            model.AddShot(sample.player, (std::max)(0.0, firedAt), ShotEnd(ring, nativeRay, metadata.maximumRange), event.device, static_cast<int>(mode), 1, instant && !nativeRay);
                            if (sequence == newestMulti && model.KeepsStreams()) RecordPellets(pawn, sample.player, (std::max)(0.0, firedAt), ring.location, event.packed, equip);
                        }

                        if (!aimContinuous || event.device <= 0) {
                            shooter.aim.Break();
                        } else {
                            const auto& previous = shooter.previous;
                            // A FireMulti's success bit covers only the first of its impacts after the game merges
                            // them, often a wall while other pellets hit, so it cannot rule a volley a miss.
                            AimShot shot{sequence, time, event.device, static_cast<int>(mode), nativeRay || (info & 1u) != 0, view.origin, view.direction};
                            double geometryTime = (previous.time + time) * 0.5;
                            if (nearbyView) {
                                shot.origin = {(previous.origin.x + view.origin.x) * 0.5, (previous.origin.y + view.origin.y) * 0.5, (previous.origin.z + view.origin.z) * 0.5};
                                shot.direction = {(previous.direction.x + view.direction.x) * 0.5, (previous.direction.y + view.direction.y) * 0.5, (previous.direction.z + view.direction.z) * 0.5};
                            }
                            shot.instant = instant && !metadata.aoe;
                            shot.projectiles = projectiles;

                            bool rayAvailable = false;
                            if (nativeRay) {
                                const auto& origin = pawn->r_vFlashLocation[slot];
                                const auto& direction = pawn->r_vFlashRayDir[slot];
                                shot.origin = {origin.X, origin.Y, origin.Z};
                                shot.direction = {direction.X, direction.Y, direction.Z};
                                rayAvailable = true;
                            } else if (instant && nearbyView) {
                                const auto endpoint = pawn->r_vFlashLocation[slot];
                                shot.direction = {endpoint.X - shot.origin.x, endpoint.Y - shot.origin.y, endpoint.Z - shot.origin.z};
                                rayAvailable = true;
                            } else if (primaryFires == 1) {
                                if (local) {
                                    auto* device = pawn->m_EquippedDevices[1];
                                    rayAvailable = ProjectileAim(pawn, device, PrimaryFireMode(device, event.device, mode), previous.time, time, shot, geometryTime);
                                }
                                if (!rayAvailable) rayAvailable = nearbyView;
                            }

                            if (rayAvailable) {
                                std::array<AimTarget, MaximumPlayers> enemies{};
                                std::size_t enemyCount = 0;
                                for (const auto& observed : currentTargets) {
                                    if (observed.team == player.team) continue;
                                    const auto target = TargetAt(observed, geometryTime);
                                    if (target.player) enemies[enemyCount++] = target;
                                }
                                shooter.aim.Shot(shot, std::span(enemies.data(), enemyCount));
                            } else {
                                shooter.aim.Break();
                            }
                        }
                    } else if (code == EventCode::Hit && aimContinuous) {
                        shooter.aim.Hit({sequence, time, event.device, static_cast<int>(mode), event.targetPlayer, (info & 2u) != 0});
                    }
                } else if (!event.repeat && (IsAbilityEquipSlot(equip) || SupportEquip(equip)) && event.device > 0 && (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti)) {
                    model.AddShot(sample.player, event.at, ShotEnd(ring, code == EventCode::FireMulti, ring.multiRange), event.device, static_cast<int>((event.packed >> 8) & 0xffu), equip);
                    if (sequence == newestMulti && model.KeepsStreams()) RecordPellets(pawn, sample.player, event.at, ring.location, event.packed, equip);
                }

                model.Consume(sample.player, event);
            }

            shooter.previous = view;
            return count;
        }

        void ProcessSummons(double polled) {
            for (auto& summon : extraReads.Summons()) {
                std::array<GameReads::SummonEvent, RingSize> summonEvents{};
                const int read = GameReads::ReadSummonEvents(summon, summonEvents);
                for (int i = 0; i < read; ++i) {
                    const auto& flash = summonEvents[static_cast<std::size_t>(i)];
                    if (static_cast<EventCode>((flash.packed >> 16) & 0xffu) != EventCode::Hit) continue;
                    Event event;
                    event.packed = flash.packed;
                    event.at = (std::max)(0.0, model.View().seconds - polled * (1.0 - (i + 0.5) / read));
                    event.targetPlayer = TargetPlayer(flash.target);
                    event.shield = !event.targetPlayer && ShieldTarget(flash.target);
                    event.amount = flash.amount;
                    event.info = static_cast<std::uint32_t>(flash.info);
                    event.where = {flash.location.X, flash.location.Y, flash.location.Z};
                    event.device = flash.device;
                    event.summon = summon.bot;
                    model.Consume(summon.owner, event);
                }
            }
        }

        // Whether everyone is still shown as they were a while ago.
        bool ShowsThePast(double time) {
            // A time lapse ends before everyone has been sent as they are now, and even a short one has to leave a gap in the tracks.
            if (LiveAs(GameContext::LocalController, playerControllerClass) && GameContext::InTimeLapse()) timeLapseUntil = time + LongestTrackGap;
            return time < timeLapseUntil;
        }

        // The past is recorded already. Only what was playing as it began still ends.
        void PassTimeLapse() {
            ownCapture.Reset();
            for (const auto& heard : SoundCapture::Take()) {
                if (heard.kind == SoundKind::End || heard.kind == SoundKind::StopPlaying) soundFiler.File(model, std::span(&heard, 1), {}, 0, startTime);
            }
            for (const auto& [id, player] : model.View().players)
                model.BreakObservation(id);
            model.Track();
        }

        void MaybePublish(ULONGLONG now) {
            const auto currentPublished = published.load(std::memory_order_relaxed);
            const auto& currentView = model.View();
            const bool stateChanged = !currentPublished || currentPublished->session != currentView.session || currentPublished->recap.active != currentView.recap.active || currentPublished->betweenRounds != currentView.betweenRounds || currentPublished->beforeFirstRound != currentView.beforeFirstRound || (currentPublished->winningTeam >= 0) != (currentView.winningTeam >= 0);
            const bool uiNeedsFastUpdates = overlayState.menuOpen.load(std::memory_order_relaxed) || currentView.recap.active || currentView.betweenRounds || currentView.beforeFirstRound || currentView.winningTeam >= 0;
            const ULONGLONG publishInterval = uiNeedsFastUpdates ? 250 : 2500;
            if (!lastPublish || stateChanged || now - lastPublish >= publishInterval) {
                PublishAim();
                Publish();
            }
        }

        void Poll() {
            if (Combat::Apply(model) && !model.View().active) {
                Publish();
                Save();
            }

            memory.Reset();
            const auto watchedBefore = watched;
            std::size_t watchedBeforeCount = std::exchange(watchedCount, 0);
            polledAims.clear();
            polledSteps.clear();
            polledAims.swap(keptAims);
            polledSteps.swap(queueSteps);
            const std::int64_t pollTicks = Ticks();

            auto* world = GameContext::WorldInfo;
            if (!GameContext::isInGame.load(std::memory_order_acquire) || !LiveAs(world, worldInfoClass) || world->bDeleteMe) {
                SoundCapture::Listen(nullptr);
                Finish();
                needSession = true;
                return;
            }

            auto* game = world->GRI;
            if (!LiveAs(game, gameRepInfoClass) || game->bDeleteMe || !std::isfinite(world->TimeSeconds)) return;

            const double time = world->TimeSeconds;
            const bool replay = LiveAs(GameContext::LocalController, demoRecSpectatorClass);
            const bool changed = worldIdentity != reinterpret_cast<std::uintptr_t>(world) || gameIdentity != reinterpret_cast<std::uintptr_t>(game) || gameObjectIndex != game->ObjectInternalInteger;
            const bool rewind = time < lastTime || game->ElapsedTime + 5 < lastElapsed;
            const bool seek = replay && time - lastTime > 2.0;
            const double sinceLastPoll = time - lastTime;
            const double polled = std::clamp(sinceLastPoll, 0.0, double{LongestFlashRead});

            needSession = needSession || changed || rewind || seek;
            worldIdentity = reinterpret_cast<std::uintptr_t>(world);
            gameIdentity = reinterpret_cast<std::uintptr_t>(game);
            if (changed) resultDeadline = 0;
            gameObjectIndex = game->ObjectInternalInteger;
            lastTime = time;
            lastElapsed = game->ElapsedTime;

            if (needSession) {
                if (!game->bMatchHasBegun || game->bMatchIsOver) {
                    Finish();
                    if (game->bMatchIsOver) LateResult(game);
                    return;
                }
                BeginSession(world, game, time, replay, watchedBeforeCount);
            }

            const bool hearing = model.View().active && model.KeepsStreams() && SoundsHooked();
            SoundCapture::Listen(hearing ? world : nullptr);
            if (!model.View().active) return;

            model.SetTime((std::max)(0.0, time - startTime), world->TimeDilation, game->ElapsedTime);
            const double timeRate = model.View().timeRate;
            if (!model.View().matchId && !model.View().replay) model.SetMatchId(GameContext::PublicMatchId());
            if (ShowsThePast(time)) {
                PassTimeLapse();
                MaybePublish(GetTickCount64());
                return;
            }

            const auto tickClock = [&](std::int64_t ticks) { return model.View().seconds - std::clamp(static_cast<double>(pollTicks - ticks) / static_cast<double>(ticksPerSecond) * timeRate, 0.0, polled); };
            for (const auto& aim : polledAims) {
                model.AddAim(aim.player, {static_cast<float>(tickClock(aim.ticks)), aim.yaw, aim.pitch});
            }
            ownCapture.File(model, static_cast<double>(pollTicks) / static_cast<double>(ticksPerSecond));

            const auto arrival = [&](int player, std::int64_t sequence) -> std::optional<double> {
                for (const auto& step : polledSteps) {
                    if (step.player == player && step.queueIndex >= sequence) return tickClock(step.ticks);
                }
                return std::nullopt;
            };

            const ULONGLONG now = GetTickCount64();
            const bool namesDue = !lastNames || now - lastNames >= 1000;
            RosterPass roster;
            if (!CollectRoster(game, namesDue, roster)) return;

            Combat::Collect(std::span(roster.entries.data(), roster.count), model.View().seconds);

            std::array<TargetObservation, MaximumPlayers> currentTargets{};
            const std::size_t currentTargetCount = ObserveTargets(roster, world, time, currentTargets);
            const std::span<const TargetObservation> targetsSpan(currentTargets.data(), currentTargetCount);

            std::size_t eventsRead = 0;
            for (std::size_t i = 0; i < roster.count; ++i) {
                const auto& entry = roster.entries[i];
                auto* pawn = entry.pawn;

                Sample sample;
                sample.player = entry.id;
                sample.time = time;
                if (pawn) {
                    sample.pawn = reinterpret_cast<std::uintptr_t>(pawn);
                    sample.pawnId = pawn->r_nPawnId;
                    sample.position = {pawn->Location.X, pawn->Location.Y, pawn->Location.Z};
                    sample.yaw = pawn->Rotation.Yaw;
                    sample.pitch = ViewPitch(pawn, roster.localPawn);
                    sample.falling = pawn->Physics.GetValue() == EPhysics::PHYS_Falling;
                    sample.state = AnimationState(pawn) | (roster.avatars[i] ? TrackAvatar : 0u);
                    sample.alive = pawn->Health > 0 && !pawn->r_DeathInfo.bDead;
                    sample.queueIndex = pawn->r_nFlashQueIndex;
                    sample.firstValid = pawn->r_nFirstValidFlashEventIdx;
                    static_assert(std::extent_v<decltype(pawn->r_nFlashEvent)> == RingSize);
                    static_assert(std::extent_v<decltype(pawn->r_EquipDeviceInfo)> == EquipSlots);
                    for (std::size_t slot = 0; slot < EquipSlots; ++slot) {
                        sample.devices[slot] = pawn->r_EquipDeviceInfo[slot].nDeviceId;
                    }
                }

                auto& player = *roster.rosterPlayers[i];
                const auto baselines = player.baselines;
                const auto dropped = player.dropped;
                const auto range = model.Observe(sample);
                if (!pawn) continue;

                if (model.PawnReadDue(entry.id)) {
                    PawnReading reading;
                    if (GameReads::ReadPawn(static_cast<const ATgPawn_Character*>(pawn), reading)) model.SetPawnReading(entry.id, reading);
                }

                const bool local = player.local && pawn == roster.localPawn;
                if (model.KeepsStreams()) {
                    Watched next{pawn, pawn->ObjectInternalInteger, entry.id, sample.queueIndex, local};
                    const auto before = std::find_if(watchedBefore.begin(), watchedBefore.begin() + watchedBeforeCount, [&](const Watched& earlier) { return earlier.pawn == pawn && earlier.objectIndex == next.objectIndex && earlier.own == local; });
                    if (before != watchedBefore.begin() + watchedBeforeCount) {
                        next.aimKept = before->aimKept;
                        next.yaw = before->yaw;
                        next.pitch = before->pitch;
                        next.aimTicks = before->aimTicks;
                        next.heldTicks = before->heldTicks;
                    }
                    watched[watchedCount++] = next;
                    idleCapture.Watch(model, entry.id, i, pawn, local);
                }

                eventsRead += ProcessPlayerRing(pawn, player, sample, range, baselines, dropped, local, time, sinceLastPoll, polled, targetsSpan, arrival);
            }

            auto* ownController = GameContext::LocalController;
            watchedWorld = world;
            const bool controllerLive = LiveAs(ownController, playerControllerClass);
            watchedController = roster.localPawn && controllerLive && ownController->Pawn == roster.localPawn ? ownController : nullptr;
            if (model.KeepsStreams()) {
                std::array<OwnCapture::Seen, MaximumPlayers> players{};
                for (std::size_t i = 0; i < watchedCount; ++i)
                    players[i] = {watched[i].pawn, model.StreamSlot(watched[i].player)};
                ownCapture.Follow(controllerLive ? static_cast<const ATgPlayerCamera*>(ownController->PlayerCamera) : nullptr, roster.localPawn, std::span(players.data(), watchedCount));
            }

            previousTargetCount = 0;
            for (const auto& observed : targetsSpan) {
                if (observed.alive) {
                    previousTargets[previousTargetCount++] = observed;
                    continue;
                }
                for (std::size_t s = 0; s < shooterCount; ++s) {
                    shooters[s].aim.BreakTarget(observed.id);
                }
            }

            Combat::Apply(model);
            for (const auto& [id, player] : model.View().players) {
                if (!roster.WasSeen(id)) model.BreakObservation(id);
            }
            if (namesDue) lastNames = now;

            model.SetOutcome(ReadWinner(game), std::span<const std::pair<int, int>>(roster.teamScores.data(), roster.teamScoreCount));
            if (roster.localPawn) model.SetLocalDead(roster.localPawn->Health <= 0 || roster.localPawn->r_DeathInfo.bDead);

            auto* tg = static_cast<ATgRepInfo_Game*>(game);
            const bool tgLive = LiveAs(tg, repInfoGameClass);
            if (tgLive) {
                static GameReads::ClassName scoreScene{"UIHudScore"};
                auto* const hud = GameContext::isInGame.load(std::memory_order_acquire) ? static_cast<ATgClientHUD*>(GameContext::LocalHud) : nullptr;
                const bool gatesOpen = tg->r_bSpawnGatesOpen || tg->r_bAttackersSpawnGatesOpen || tg->r_bDefendersSpawnGatesOpen;
                // Finding the scene takes a walk over all of the HUD's.
                const float setupLeft = !gatesOpen && hud && hud->m_pMovie ? GameReads::ReadRoundSetupTimer(hud->m_pMovie, scoreScene) : 0.0f;
                model.SetRoundState(tg->r_bRoundEnding, gatesOpen, tg->r_bSpawnGatesOpenedAtLeastOnce, setupLeft);
                // While they are dead the row may be of the player they watch.
                if (namesDue && hud && hud->m_pMovie && watchedController && roster.localPawn->Health > 0) NameLoadout(hud->m_pMovie, roster);
            }

            roster.pollRoster.entries = std::span<const GameReads::RosterEntry>(roster.rosterEntries.data(), roster.count);
            extraReads.Record(model, tgLive ? tg : nullptr, roster.pollRoster, GameContext::LocalController, GameContext::ReplicationInfo, static_cast<float>(startTime), pawnPlayers, eventsRead);
            ProcessSummons(polled);

            if (hearing) {
                std::array<SoundCapture::PawnSlot, MaximumPlayers> pawnSlots{};
                for (std::size_t i = 0; i < roster.count; ++i) {
                    pawnSlots[i] = {reinterpret_cast<std::uintptr_t>(roster.rosterEntries[i].pawn), model.StreamSlot(roster.rosterEntries[i].id)};
                }
                soundFiler.File(model, SoundCapture::Take(), std::span(pawnSlots.data(), roster.count), GameReads::ReadSoundPool(world), startTime);
            }

            model.Track();
            const bool practice = Practice(game);
            model.SetPractice(practice, practice ? Calibrate(roster.localPawn) : Calibration{});

            if (game->bMatchIsOver) {
                Finish(true);
                needSession = true;
            } else {
                MaybePublish(now);
            }
        }

        void PollHealFeedMode(ULONGLONG now) {
            constexpr ULONGLONG Interval = 2000;
            static ULONGLONG lastRead = 0;
            if (!GameContext::isInGame.load(std::memory_order_relaxed) || (lastRead && now - lastRead < Interval)) return;
            lastRead = now;

            // Tick runs inside ProcessEvent, so the controller can already be gone at match end. ProcessEvent on a
            // dead controller leaves the return value unset, so the settings pointer is validated too.
            static const UTgClientSettings* settings = nullptr;
            if (!LiveAs(settings, clientSettingsClass)) {
                auto* const controller = static_cast<ATgPlayerController*>(GameContext::LocalController);
                settings = LiveAs(controller, tgPlayerControllerClass) && !controller->bDeleteMe ? controller->STATIC_GetClientSettings() : nullptr;
                if (!LiveAs(settings, clientSettingsClass)) {
                    settings = nullptr;
                    return;
                }
            }
            gameHealFeedMode.store(std::clamp(settings->nHealFeedMode, 0, 2), std::memory_order_relaxed);
        }

        // The match about to be played, as far as it is known.
        struct NextMatch {
            struct Entry {
                LobbyUpdates::Pick look;
                int team = -1;
                bool local = false;

                bool operator==(const Entry&) const = default;
            };

            std::string map;
            std::map<int, Entry> players;

            bool operator==(const NextMatch&) const = default;
        };

        // The draft names the map and what each ally who has locked in will wear.
        std::optional<NextMatch> ReadDraft() {
            static bool drafting = false;
            // The last lobby is kept until the next one's first update, which can come after its draft has opened.
            static std::uint64_t pastLobby = 0;
            const bool draftingNow = GameContext::isInDraft.load(std::memory_order_acquire);
            const std::uint64_t lobby = LobbyUpdates::LobbyId();
            if (std::exchange(drafting, draftingNow) && !draftingNow) pastLobby = lobby;
            if (!draftingNow || lobby == pastLobby) return std::nullopt;

            const auto draft = LobbyUpdates::CurrentDraft();
            NextMatch next;
            if (draft) next.map = MapNames::Package(draft->map);
            if (next.map.empty()) return std::nullopt;
            for (const auto& [id, pick] : draft->locked)
                next.players[id].look = pick;
            return next;
        }

        // Its world has everyone's champion and skins with their info, enemies' too, long before their pawns are in sight.
        std::optional<NextMatch> ReadWorld() {
            auto* world = GameContext::WorldInfo;
            if (!GameContext::isInGame.load(std::memory_order_acquire) || !LiveAs(world, worldInfoClass) || world->bDeleteMe) return std::nullopt;
            auto* game = world->GRI;
            if (!LiveAs(game, gameRepInfoClass) || game->bDeleteMe || game->bMatchHasBegun || game->bMatchIsOver || Practice(game) || LiveAs(GameContext::LocalController, demoRecSpectatorClass)) return std::nullopt;
            const auto infos = Roster(game);
            if (!infos) return std::nullopt;

            NextMatch next;
            next.map = ReadMapName(world);
            for (auto* info : *infos) {
                auto* pri = Participant(info);
                if (!pri || pri->r_nProfileId <= 0 || pri->r_nSkinId < 0 || pri->r_nWeaponSkinId < 0) continue;
                auto* team = pri->r_TaskForce;
                next.players[pri->PlayerID] = {
                    {pri->r_nProfileId, pri->r_nSkinId, pri->r_nWeaponSkinId, pri->r_nMountSkinId},
                    LiveAs(team, repInfoTaskForceClass) && !team->bDeleteMe ? team->TeamIndex : -1,
                    pri == GameContext::ReplicationInfo,
                };
            }
            return next;
        }

        void LookAhead(ULONGLONG now) {
            // Connecting and the loading screen come between the draft and the match's world, and tell of neither.
            constexpr ULONGLONG Interval = 250, LongestGap = 30000;
            static ULONGLONG lastLook = 0, lastKnown = 0;
            static std::optional<NextMatch> known;
            if (now - lastLook < Interval) return;
            lastLook = now;

            auto next = ReadDraft();
            if (model.View().active || !recording.load(std::memory_order_relaxed)) {
                next.reset();
            } else {
                if (!next) next = ReadWorld();
                if (next)
                    lastKnown = now;
                else if (now - lastKnown < LongestGap)
                    return;
            }
            if (next == known) return;
            known = std::move(next);
            if (!known) {
                upcoming.store(nullptr, std::memory_order_release);
                return;
            }

            auto match = std::make_shared<Snapshot>();
            match->session = nextSession + 1;
            match->map = known->map;
            match->streams = std::make_shared<Streams>();
            for (const auto& [id, entry] : known->players) {
                Player& player = match->players[id];
                player.id = id;
                player.team = entry.team;
                player.local = entry.local;
                player.profile = entry.look.champion;
                player.skin = entry.look.skin;
                player.weaponSkin = entry.look.weaponSkin;
                player.mountSkin = entry.look.mountSkin;
            }
            upcoming.store(std::move(match), std::memory_order_release);
        }

    } // namespace

    void Update(const ProductRuntimeContext::Update&, HWND window) {
        gameWindow.store(window, std::memory_order_relaxed);
        DWORD expected = 0;
        ownerThread.compare_exchange_strong(expected, GetCurrentThreadId(), std::memory_order_relaxed);
    }

    void Tick() {
        if (GetCurrentThreadId() != ownerThread.load(std::memory_order_relaxed) || inTick) return;
        Watch();

        const ULONGLONG now = GetTickCount64();
        if (lastPoll && now - lastPoll < 50) return;
        lastPoll = now;

        struct Scope {
            Scope() {
                inTick = true;
            }
            ~Scope() {
                inTick = false;
            }
        } scope;

        static bool warmedInMenu = false;
        if (!warmedInMenu && !GameContext::isInGame.load(std::memory_order_relaxed)) {
            warmedInMenu = true;
            Combat::Start();
            if (recording.load(std::memory_order_relaxed)) (void)SoundsHooked();
        }

        Quality::PollLiveVideoSettings(now);
        PollHealFeedMode(now);
        // In the menu already, as only the lobby before a match names the parties.
        LobbyUpdates::EnsureInstalled();
        Poll();
        LookAhead(now);
    }

    void SetRecording(const bool value) {
        recording.store(value, std::memory_order_relaxed);
    }

    bool Recording() {
        return recording.load(std::memory_order_relaxed);
    }

    int GameHealFeedMode() {
        return gameHealFeedMode.load(std::memory_order_relaxed);
    }

    std::shared_ptr<const Snapshot> Read() {
        return published.load(std::memory_order_acquire);
    }

    std::shared_ptr<const Snapshot> Upcoming() {
        return upcoming.load(std::memory_order_acquire);
    }

    std::filesystem::path CookedFolder() {
        wchar_t executable[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
        if (!length || length >= MAX_PATH) return {};
        return std::filesystem::path(executable).parent_path().parent_path().parent_path() / L"ChaosGame" / L"CookedPCConsole";
    }

    bool GameWindowFocused() {
        DWORD process = 0;
        const HWND foreground = GetForegroundWindow();
        return foreground && GetWindowThreadProcessId(foreground, &process) && process == GetCurrentProcessId();
    }

    void HoldCursorHere() {
        GetCursorPos(&heldCursor);
    }

    std::pair<int, int> ReturnCursor() {
        POINT cursor{};
        if (!GetCursorPos(&cursor)) return {0, 0};
        SetCursorPos(heldCursor.x, heldCursor.y);
        return {cursor.x - heldCursor.x, cursor.y - heldCursor.y};
    }

    double MonitorRefreshSeconds() {
        constexpr ULONGLONG ReadIntervalMs = 1000;
        static double seconds = 1.0 / 60.0;
        static ULONGLONG lastRead = 0;
        const ULONGLONG now = GetTickCount64();
        if (lastRead && now - lastRead < ReadIntervalMs) return seconds;
        lastRead = now;

        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof(monitor);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        const HMONITOR handle = MonitorFromWindow(gameWindow.load(std::memory_order_relaxed), MONITOR_DEFAULTTOPRIMARY);
        if (handle && GetMonitorInfoW(handle, &monitor) && EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) {
            seconds = 1.0 / mode.dmDisplayFrequency;
        }
        return seconds;
    }

    std::pair<int, int> GameWindowSize() {
        RECT client{};
        GetClientRect(gameWindow.load(std::memory_order_relaxed), &client);
        return {client.right, client.bottom};
    }

} // namespace MatchLedger::Runtime
