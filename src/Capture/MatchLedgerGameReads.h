#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
#include "Model/MatchLedgerModel.h"
#include "SDK.hpp"

// Game object readers used during live polling, audio capture, and killcam rendering.
// Every raw engine dereference runs under __try so stale pointers fault locally without VirtualQuery overhead.
namespace MatchLedger::GameReads {

    struct Registry {
        void** data;
        int unused;
        int count;
    };

    template<class T>
    struct ArrayView {
        T* data;
        int count;
        int capacity;
    };

    static_assert(sizeof(Registry) == sizeof(TAntiCheatArray<UObject*>));
    static_assert(sizeof(ArrayView<void*>) == sizeof(TArray<void*>));
    static_assert(offsetof(ULocalPlayer, ViewportClient) == 0x98 && offsetof(UGameViewportClient, Viewport) == 0x70);

    // The FViewport the game window's scene renders into; null before the game has one.
    inline const void* ReadGameViewport(const ULocalPlayer* player) noexcept {
        __try {
            const UGameViewportClient* client = player ? player->ViewportClient : nullptr;
            const void* viewport = nullptr;
            if (client) std::memcpy(&viewport, &client->Viewport, sizeof(viewport));
            return viewport;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    inline bool ReadObjectIndex(const UObject* object, int* index) noexcept {
        __try {
            *index = object->ObjectInternalInteger;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // A live object's GObjects slot points back at it, guaranteeing it is readable to the end of its class.
    inline bool Registered(const UObject* object) {
        int index = -1;
        if (!object || !UObject::GObjects || !ReadObjectIndex(object, &index) || index < 0) return false;

        Registry registry{};
        std::memcpy(&registry, UObject::GObjects, sizeof(registry));
        if (index >= registry.count || registry.count > 4000000 || !registry.data) return false;

        return UObject::GetGlobalObjects().GetByIndex(index) == object;
    }

    // StaticClass's first call walks all objects; classes here match by name once and by pointer thereafter.
    struct ClassName {
        const char* name;
        const UClass* found = nullptr;
    };

    inline bool NameIs(const UObject* object, const char* name) noexcept {
        __try {
            Registry names{};
            std::memcpy(&names, FName::GNames, sizeof(names));
            const int index = object->Name.Index;
            if (!names.data || index < 0 || index >= names.count || names.count > 4000000) return false;

            const FNameEntry* entry = FName::GetGlobalNames().GetByIndex(index);
            if (!entry || entry->IsWide()) return false;

            for (std::size_t i = 0; i < 128; ++i) {
                if (entry->Name[i] != name[i]) return false;
                if (!name[i]) return true;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Readable from any thread: FName::GNames only grows, and concurrent reallocation faults under __try.
    inline int NameCount() noexcept {
        __try {
            Registry names{};
            std::memcpy(&names, FName::GNames, sizeof(names));
            return names.data && names.count > 0 && names.count <= 4000000 ? names.count : 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // Copies a narrow FName, null-terminated, into out. Returns false if missing or wide.
    inline bool ReadName(int index, char* out, std::size_t size) noexcept {
        __try {
            const FNameEntry* entry = FName::GetGlobalNames().GetByIndex(index);
            if (!entry || entry->IsWide() || !size) return false;

            std::size_t i = 0;
            for (; i + 1 < size && entry->Name[i]; ++i)
                out[i] = entry->Name[i];
            out[i] = 0;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    inline bool OfClass(const UObject* object, ClassName& wanted) noexcept {
        __try {
            const UClass* cls = object->Class;
            for (int depth = 0; cls && depth < 64; ++depth) {
                if (cls == wanted.found) return true;
                if (!wanted.found && NameIs(cls, wanted.name)) {
                    wanted.found = cls;
                    return true;
                }
                cls = static_cast<const UClass*>(cls->SuperField);
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    inline bool LiveAs(const UObject* object, ClassName& wanted) {
        return Registered(object) && OfClass(object, wanted);
    }

    // Object validated once; skipped in GObjects lookups while both address and ObjectInternalInteger stay unchanged.
    struct KnownObject {
        const void* object = nullptr;
        int index = -1;
    };

    inline bool Know(KnownObject& known, const UObject* object, ClassName& wanted) {
        if (object && known.object == object) return true;
        known = {};
        if (!LiveAs(object, wanted)) return false;
        known = {object, object->ObjectInternalInteger};
        return true;
    }

    // Camera kick from a player's newest shot (TgPawn.AddVisualRecoil). AppliedAt is on the world clock.
    struct VisualRecoil {
        UTgGameplayCurvesSet_RecoilVisual* curves = nullptr;
        FRotator turn{};
        float appliedAt = 0.0f;
        float length = 0.0f;
    };

    // High-frequency pawn state sampled every game tick: flash queue index and view rotation in engine units.
    struct FastReading {
        int queueIndex = -1;
        int yaw = 0;
        int pitch = 0;
        bool aimed = false;
    };

    // One event's entries from the parallel flash ring arrays, plus the shared FireMulti max range.
    struct RingEntry {
        FVector location{};
        FVector direction{};
        float refire = 0.0f;
        float multiRange = 0.0f;
        int info = 0;
    };

    enum class ChampionMarks : std::uint8_t {
        None,
        Omen,
        Lillith,
        Lex,
        Seris
    };

    struct ChampionReads {
        MeterKind meter = MeterKind::None;
        ChampionMarks marks = ChampionMarks::None;
        bool avatar = false; // Imani's dragon, a pawn of its own that knows hers.
    };

    // A player-owned summon (pet, turret, illusion) discovered during deployable walks and polled each frame after.
    struct Summon {
        KnownObject pawn;
        int owner = 0;
        int bot = 0;
        int pawnId = 0;
        std::int64_t lastFlash = 0;
        bool read = false;
        bool fromStart = false;
    };

    struct SummonEvent {
        std::uint32_t packed = 0;
        AActor* target = nullptr;
        float amount = 0.0f; // Hit damage stored in the refire slot, matching player rings.
        int info = 0;
        int device = 0;
        FVector location{};
    };

    // Wwise emitter ownership read inside the game's PostEvent/SetSwitch call; pointers are only compared, never dereferenced later.
    struct SoundOwner {
        std::uintptr_t owner = 0;
        std::uintptr_t ownerOwner = 0;
        std::uintptr_t instigator = 0;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        bool placed = false;
    };

    static_assert(offsetof(UActorComponent, Owner) == 0x78 && offsetof(AActor, Location) == 0x80 && offsetof(AActor, Owner) == 0xC4 && offsetof(AActor, Instigator) == 0x118);

    inline bool ReadSoundOwner(std::uint64_t component, SoundOwner& read) noexcept {
        __try {
            const auto* owner = reinterpret_cast<const UActorComponent*>(component)->Owner;
            if (!owner) return false;
            read.owner = reinterpret_cast<std::uintptr_t>(owner);
            read.ownerOwner = reinterpret_cast<std::uintptr_t>(owner->Owner);
            read.instigator = reinterpret_cast<std::uintptr_t>(owner->Instigator);
            read.x = owner->Location.X;
            read.y = owner->Location.Y;
            read.z = owner->Location.Z;
            read.placed = std::isfinite(read.x) && std::isfinite(read.y) && std::isfinite(read.z);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static_assert(offsetof(AWorldInfo, TimeSeconds) == 0x4EC && offsetof(AWorldInfo, MySoundComponentPool) == 0x734);

    inline bool ReadWorldSeconds(const AWorldInfo* world, double& seconds) noexcept {
        __try {
            seconds = world->TimeSeconds;
            return std::isfinite(seconds);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    inline std::uintptr_t ReadSoundPool(const AWorldInfo* world) noexcept {
        __try {
            return reinterpret_cast<std::uintptr_t>(world->MySoundComponentPool);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    // Roster entry validated on the current poll; pawn may be null while dead or loading.
    struct RosterEntry {
        const ATgPawn* pawn = nullptr;
        const ATgRepInfo_Player* info = nullptr;
        int id = 0;
    };

    struct PollRoster {
        std::span<const RosterEntry> entries;
        // First two task forces seen, ordered by team index; only used for pointer comparison.
        std::array<const ATgRepInfo_TaskForce*, 2> teams{};
        std::array<int, 2> teamIndexes{};
    };

    float ReadRoundSetupTimer(const UUIGameMoviePlayer* movie, ClassName& scoreScene) noexcept;
    // The text of the HUD's card row that names the loadout, whose id it tells. Null while there is no such row.
    UGFxObject* ReadLoadoutLabel(const UUIGameMoviePlayer* movie, ClassName& cardScene, int& loadout) noexcept;
    bool ReadLabel(UGFxObject* label, UFunction* getText, UGFxObject_GetText_Params& params) noexcept;
    bool ReadPawn(const ATgPawn_Character* pawn, PawnReading& reading) noexcept;
    bool ReadInfo(const ATgRepInfo_Player* info, InfoReading& reading) noexcept;
    bool ReadCharges(const ATgRepInfo_Player* info, ChargesRecord& charges) noexcept;
    bool ReadVisualRecoil(const ATgPawn* pawn, VisualRecoil& kick) noexcept;
    bool ReadFast(const ATgPawn* pawn, int objectIndex, bool own, const AController* controller, FastReading& reading) noexcept;
    bool SampleRecoilCurve(UTgGameplayCurvesSet_RecoilVisual* curves, UFunction* getDistributionValue, std::int16_t (&samples)[RecoilCurveSamples]) noexcept;
    bool ReadRingEntry(const ATgPawn* pawn, std::size_t slot, RingEntry& entry) noexcept;
    bool ReadFireMulti(const ATgPawn* pawn, PelletRecord& volley) noexcept;
    int ReadSummonEvents(Summon& summon, std::array<SummonEvent, RingSize>& out) noexcept;

    class PawnPlayerTable {
    public:
        void Clear();
        void Set(int pawnId, int playerId);
        int Find(int pawnId) const;

    private:
        struct Entry {
            int pawnId = 0;
            int playerId = 0;
        };

        static std::size_t Hash(std::uint32_t x) noexcept;

        std::vector<Entry> entries_;
        std::size_t count_ = 0;
    };

    // Session-scoped reader for secondary streams (effects, status, objectives, deployables, pets, projectiles).
    // Caches object validations per session and staggers heavy reads across polls.
    class ExtraReads {
    public:
        std::span<Summon> Summons();
        const Summon* FindSummon(int pawnId) const;
        void Reset();
        void Record(Model& model, const ATgRepInfo_Game* game, PollRoster roster, const APlayerController* controller, const ATgRepInfo_Player* localInfo, float startTime, const PawnPlayerTable& pawnPlayers, std::size_t eventsRead);

    private:
        static constexpr int NoProjectileYet = -1;
        static constexpr int MostLookedUpInFrame = 4;

        struct Player {
            int id = 0;
            int pawnId = 0;
            ChampionReads champion;
            KnownObject effectManager;
        };

        struct DeployableCursor {
            KnownObject info;
            KnownObject actor;
            float lifespanSync = 0.0f;
            float endsAt = 0.0f;
            enum class Bombs : std::uint8_t {
                Unchecked,
                Waiting,
                None
            } bombs = Bombs::Unchecked;
        };

        // A fire that burns, looked at every poll as it spreads.
        struct FireCursor {
            KnownObject actor;
            int id = 0;
            std::array<std::uint8_t, 100> heats{};
        };

        struct PawnCursor {
            KnownObject pawn;
            PieceKind kind = PieceKind::Empty;
        };

        struct Poll {
            Model& model;
            const PollRoster& roster;
            const PawnPlayerTable& pawnPlayers;
        };

        Player& GetPlayer(int id);
        static int PawnId(const ATgPawn* pawn) noexcept;
        static std::uint8_t SlotOfObject(const Poll& poll, const void* object);
        static std::uint8_t TeamOfObject(const PollRoster& roster, const void* object);
        static std::uint8_t SlotOfPawnId(const Poll& poll, int pawnId);
        static std::uint8_t CountByte(int value);
        static void RecordStatus(const Poll& poll, const RosterEntry& entry, const Player& player, bool local);
        void RecordObjective(const Poll& poll, const ATgRepInfo_Game* game, float startTime);
        void RecordDeployables(const Poll& poll, const ATgRepInfo_Game* game, float startTime, std::array<PieceRecord, MaximumPiecesInFrame>& pieces, std::size_t& pieceCount);
        void RecordPets(const Poll& poll, const ATgRepInfo_Game* game, float startTime, std::array<PieceRecord, MaximumPiecesInFrame>& pieces, std::size_t& pieceCount);
        void RecordProjectiles(const Poll& poll, const APlayerController* controller);
        static void RecordFire(const Poll& poll, FireCursor& fire, float at);

        std::array<Player, MaximumPlayers> players_{};
        std::size_t playerCount_ = 0;
        std::array<DeployableCursor, MaximumDeployablesInFrame> deployables_{};
        std::size_t deployableCount_ = 0;
        std::array<FireCursor, 4> fires_{};
        std::array<PawnCursor, 64> pawns_{};
        std::size_t pawnCount_ = 0;
        std::array<Summon, MaximumPetsInFrame> summons_{};
        std::size_t summonCount_ = 0;
        std::array<KnownObject, 4> capturePoints_{};
        KnownObject controller_{};
        int lastProjectile_ = NoProjectileYet;
        std::size_t slowInfoTurn_ = 0; // Whose slow read comes next, by place in the roster.
    };

} // namespace MatchLedger::GameReads
