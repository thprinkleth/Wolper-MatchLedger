#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

// A recording stored as streams of fixed-size absolute records in time order,
// allowing random-access state lookup without replaying earlier history.
namespace MatchLedger {
    // Virtual address space for a recording; pages commit on demand. Defined with the stream file.
    class StreamMemory {
    public:
        StreamMemory() = default;
        ~StreamMemory();
        StreamMemory(const StreamMemory&) = delete;
        StreamMemory& operator=(const StreamMemory&) = delete;

        std::byte* Reserve(std::size_t bytes);
        bool Commit(std::byte* at, std::size_t bytes);

    private:
        std::byte* base_ = nullptr;
        std::size_t committed_ = 0;
    };

    // Single-writer, lock-free multi-reader append-only stream. Storage never moves,
    // and each record is written before the release store that publishes it.
    template<class T>
    class Stream {
    public:
        static_assert(std::is_trivially_copyable_v<T>);

        // Closed streams refuse records until Open(); only the writer reads capacity_.
        void Place(std::span<T> room, StreamMemory* memory = nullptr, std::size_t committedBytes = 0, bool open = true) {
            data_ = room.data();
            memory_ = memory;
            room_ = room.size();
            capacity_ = open ? room_ : 0;
            committedBytes_ = committedBytes;
            count_.store(0, std::memory_order_relaxed);
        }

        void Open() {
            capacity_ = room_;
        }

        std::size_t Room() const {
            return capacity_ - count_.load(std::memory_order_relaxed);
        }

        // Drops new records once full, preserving earliest records.
        bool Push(const T& value) {
            const auto count = count_.load(std::memory_order_relaxed);
            if (count == capacity_) return false;
            const std::size_t requiredBytes = (count + 1) * sizeof(T);
            if (requiredBytes > committedBytes_ && !GrowCommit(requiredBytes)) return false;

            data_[count] = value;
            count_.store(count + 1, std::memory_order_release);
            return true;
        }

        void Append(std::span<const T> values) {
            const auto count = count_.load(std::memory_order_relaxed);
            const auto taken = (std::min)(values.size(), capacity_ - count);
            if (!taken) return;
            const std::size_t requiredBytes = (count + taken) * sizeof(T);
            if (requiredBytes > committedBytes_ && !GrowCommit(requiredBytes)) return;

            std::memcpy(data_ + count, values.data(), taken * sizeof(T));
            count_.store(count + taken, std::memory_order_release);
        }

        std::span<const T> View() const {
            return {data_, count_.load(std::memory_order_acquire)};
        }

        // Mutable access for offline readers fixing loaded records before publication.
        std::span<T> Records() {
            return {data_, count_.load(std::memory_order_relaxed)};
        }

        // For the same readers: keeps the first of them.
        void Cut(std::size_t count) {
            if (count < count_.load(std::memory_order_relaxed)) count_.store(count, std::memory_order_relaxed);
        }

    private:
        bool GrowCommit(std::size_t requiredBytes) {
            if (requiredBytes <= committedBytes_) return true;
            if (!memory_ || !data_) return false;

            constexpr std::size_t PageBytes = 4096;
            constexpr std::size_t MediumBytes = 16 * 1024;
            constexpr std::size_t ChunkBytes = 64 * 1024;

            const std::size_t maxBytes = (room_ * sizeof(T) + PageBytes - 1) & ~(PageBytes - 1);
            const std::size_t stepTarget = committedBytes_ == 0 && requiredBytes <= PageBytes ? PageBytes : committedBytes_ < MediumBytes && requiredBytes <= MediumBytes ? MediumBytes : (requiredBytes + ChunkBytes - 1) & ~(ChunkBytes - 1);
            const std::size_t nextCommitted = (std::min)(maxBytes, stepTarget);
            if (nextCommitted <= committedBytes_) return false;
            if (!memory_->Commit(reinterpret_cast<std::byte*>(data_) + committedBytes_, nextCommitted - committedBytes_)) return false;

            committedBytes_ = nextCommitted;
            return true;
        }

        T* data_ = nullptr;
        StreamMemory* memory_ = nullptr;
        std::size_t room_ = 0;
        std::size_t capacity_ = 0;
        std::size_t committedBytes_ = 0;
        std::atomic<std::size_t> count_{0};
    };

    template<class T>
    const T* LastAt(std::span<const T> stream, float clock) {
        const auto next = std::upper_bound(stream.begin(), stream.end(), clock, [](float at, const T& record) { return at < record.at; });
        return next == stream.begin() ? nullptr : std::to_address(next - 1);
    }

    template<class T>
    std::span<const T> Window(std::span<const T> stream, float from, float to) {
        const auto first = std::lower_bound(stream.begin(), stream.end(), from, [](const T& record, float at) { return record.at < at; });
        const auto last = std::upper_bound(first, stream.end(), to, [](float at, const T& record) { return at < record.at; });
        return {first, last};
    }

    // Index entry pointing into a companion list-entry stream.
    struct ListIndexRecord {
        float at;
        std::uint32_t offset;
        std::uint16_t count;
        std::uint16_t reserved;
    };

    template<class T>
    std::span<const T> EntriesOf(const ListIndexRecord& list, std::span<const T> entries) {
        if (list.offset > entries.size() || list.count > entries.size() - list.offset) return {};
        return entries.subspan(list.offset, list.count);
    }

    template<class T>
    std::span<const T> ListAt(std::span<const ListIndexRecord> index, std::span<const T> entries, float clock) {
        const auto* list = LastAt(index, clock);
        return list ? EntriesOf(*list, entries) : std::span<const T>{};
    }

    // When the list first had such an entry, of the time it has had one without a break up to the clock.
    template<class T, class Such>
    float ListedSince(std::span<const ListIndexRecord> index, std::span<const T> entries, float clock, Such&& such) {
        constexpr int LongestWalk = 256;
        auto list = std::upper_bound(index.begin(), index.end(), clock, [](float at, const ListIndexRecord& record) { return at < record.at; });
        float since = clock;
        for (int walked = 0; walked < LongestWalk && list != index.begin(); ++walked) {
            --list;
            if (std::ranges::none_of(EntriesOf(*list, entries), such)) break;
            since = list->at;
        }
        return since;
    }

    // Track samples further apart than this are not treated as continuous movement.
    constexpr float LongestTrackGap = 0.75f;

    // Yaw and pitch are whole degrees; flags match TrackPoint.
    struct TrackRecord {
        float at;
        float x;
        float y;
        float z;
        std::int16_t yaw;
        std::int16_t pitch;
        std::uint32_t flags;
    };

    // The server flashes one projectile shot twice when the shooter's spawn request arrives after its own fire
    // (TgDevice.ProjectileFire, then the queued spawn). Recorders since 2026-11-08 omit the duplicate and set
    // ShotRepeatsLeftOut; older files have duplicates marked ShotRepeat on load.
    constexpr float LongestFlashRead = 0.25f;

    enum ShotFlag : std::uint8_t {
        ShotRepeatsLeftOut = 1,
        ShotRepeat = 2,   // Duplicate projectile flash (instant-mode shots with this bit are real bursts).
        ShotClientEnd = 4 // Instant-mode single Fire whose end is the shooter client's reported hit point.
    };

    // Slot is the equip slot that fired (0 in older files holding only primary fire).
    struct ShotRecord {
        float at;
        float x;
        float y;
        float z;
        std::int32_t device;
        std::uint8_t mode;
        std::uint8_t slot;
        std::uint8_t flags;
        std::uint8_t reserved;
    };

    static_assert(sizeof(TrackRecord) == 24 && sizeof(ShotRecord) == 24);

    // The second of a projectile shot's two flashes read from one packet, which the recorder keeps when the refire is too
    // short for its own check to tell them apart (Torvald's 0.25 s, Skye's Poison Bolts): one shot, recorded twice.
    inline bool RecordedTwice(std::span<const ShotRecord> shots, std::size_t index) {
        constexpr float SamePacket = 0.002f;
        if (index == 0 || index >= shots.size()) return false;
        const ShotRecord& shot = shots[index];
        const ShotRecord& before = shots[index - 1];
        return before.device == shot.device && before.mode == shot.mode && before.slot == shot.slot && shot.at - before.at < SamePacket;
    }

    // Replicated FireMulti pellet parameters (seed, accuracy * 1000, range, per-pellet reaches in 255ths).
    constexpr std::size_t MostPellets = 20;

    struct PelletRecord {
        float at;
        float x;
        float y;
        float z;
        float range;
        float spread;
        std::int32_t seed;
        std::uint8_t reaches[MostPellets];
        std::uint8_t count;
        std::uint8_t slot;
        std::uint8_t reserved[2];
    };

    static_assert(sizeof(PelletRecord) == 52);

    // Support devices fire kit throws outside main slots (e.g. Dredge and Mal'Damba reloads).
    constexpr bool SupportEquip(int slot) {
        return slot == 12 || slot == 14 || slot == 18;
    }

    // Core ability slots: ultimate (2), Q (3), F (4), and alternate fire (16).
    // Slot 15 is the passive ultimate-charge device, not an ultimate use.
    constexpr bool IsAbilityEquipSlot(unsigned slot) {
        return slot == 2 || slot == 3 || slot == 4 || slot == 16;
    }

    // Visual camera kick (TgPawn.AddVisualRecoil); curve values are scaled by 1/RecoilCurveScale.
    constexpr std::size_t RecoilCurveSamples = 16;
    constexpr float RecoilCurveScale = 8192;

    struct RecoilRecord {
        float at;
        float length;
        float pitch;
        float yaw;
        std::int16_t curve[RecoilCurveSamples];
    };

    static_assert(sizeof(RecoilRecord) == 48);

    struct RecoilTurn {
        float pitch = 0;
        float yaw = 0;
    };

    inline RecoilTurn RecoilAt(std::span<const RecoilRecord> kicks, float clock) {
        const auto* kick = LastAt(kicks, clock);
        if (!kick || !(kick->length > 0)) return {};
        const float share = (clock - kick->at) / kick->length;
        // Written so that a share that isn't a number leaves too: it would index the curve anywhere.
        if (!(share >= 0 && share < 1)) return {};

        const float place = share * (RecoilCurveSamples - 1);
        const auto index = (std::min)(static_cast<std::size_t>(place), RecoilCurveSamples - 2);
        const float mix = place - static_cast<float>(index);
        const float applied = (kick->curve[index] + (kick->curve[index + 1] - kick->curve[index]) * mix) / RecoilCurveScale;
        return {kick->pitch * applied, kick->yaw * applied};
    }

    // High-resolution player aim in AimUnitsPerTurn per revolution (local controller, or
    // remote 256-step replicated rotation before client smoothing, each the lower edge of its step).
    // A repeated value is where the local view held still until.
    constexpr float AimUnitsPerTurn = 65536;

    struct AimRecord {
        float at;
        std::uint16_t yaw;
        std::int16_t pitch;
    };

    static_assert(sizeof(AimRecord) == 8);

    enum OwnCameraFlag : std::uint8_t {
        OwnCameraOutside = 1,  // Behind the pawn it goes with instead of in its eyes.
        OwnCameraWholeTurn = 2 // The turn is all there is, as no aim was kept beside it.
    };

    // What the recording player's own camera showed. It goes straight from one record to the next, so only the pictures where it
    // changed its way are kept (CameraPath).
    struct OwnCameraRecord {
        static constexpr float StepsPerUnit = 4;
        static constexpr float StepsPerDegree = 256;

        float at;
        std::int32_t x; // In StepsPerUnit.
        std::int32_t y;
        std::int32_t z;
        std::int16_t yaw; // How far recoil and shake turned it off the recorded aim, in AimUnitsPerTurn.
        std::int16_t pitch;
        std::int16_t roll;
        std::uint16_t fieldOfView; // Across, in StepsPerDegree.
        std::uint8_t target;       // The slot of the player whose pawn it goes with, NoStreamPlayer for anything else.
        std::uint8_t flags;
        std::uint16_t frames; // Pictures the game drew since the last record with a number here. About one a second has one, the rest 0.
    };

    enum class OwnActionKind : std::uint8_t {
        Press = 1, // Asked the server for a fire, ahead of a build-up.
        Start = 2, // A fire loop began.
        Stop = 3,
        Reload = 4
    };

    // What the recording player's own game did at once, whose word from the server comes back later in the flash ring.
    struct OwnActionRecord {
        float at;
        float seconds;     // How long a reload takes, 0 for the rest.
        std::uint8_t slot; // Equip slot.
        OwnActionKind kind;
        std::uint8_t mode; // Fire mode.
        std::uint8_t reserved;
    };

    static_assert(sizeof(OwnCameraRecord) == 28 && sizeof(OwnActionRecord) == 12);

    struct VitalsRecord {
        float at;
        std::uint16_t health;
        std::uint16_t maxHealth;
        std::uint16_t shield;
        std::uint16_t maxShield;
        std::uint16_t armor;
        std::uint16_t maxArmor;
    };

    enum StateFlag : std::uint32_t {
        // From the pawn.
        StateDead = 1u << 0,
        StateLifted = 1u << 1,
        StateBanished = 1u << 2,
        StateAfk = 1u << 3,
        StateInShop = 1u << 4,
        StateGrabbed = 1u << 5,
        StateCharging = 1u << 6,
        StateInCombat = 1u << 7,
        StateNearPoint = 1u << 8,
        StateNearPayload = 1u << 9,
        StateVisibleToEnemies = 1u << 10,
        // From the player info.
        StateNeedsHealing = 1u << 13,
        StateDisconnected = 1u << 14,
        StateRevealed = 1u << 15,
        StateUltReady = 1u << 16
    };

    // Bits 11-12 hold crit counter (r_nCriticalHit); upper bits pack surrender vote,
    // per-team map visibility, and r_nVisibilityMask.
    constexpr int StateCritShift = 11;
    constexpr int StateSurrenderShift = 17;
    constexpr int StateMapVisibleShift = 19;
    constexpr int StateVisibilityShift = 22;
    constexpr std::uint32_t StatePawnFlags = 0x1fff;
    constexpr std::uint32_t StateInfoFlags = ~StatePawnFlags;

    // What TgPawn says of itself beside the flags, each what the player's own camera shows by.
    enum StateCondition : std::uint32_t {
        ConditionDazed = 1u << 0,
        ConditionMarked = 1u << 1,
        ConditionBleeding = 1u << 2,
        ConditionOnFire = 1u << 3,
        ConditionRooted = 1u << 4,
        ConditionKnockedBack = 1u << 5,
        ConditionPoisoned = 1u << 6,
        ConditionSlowed = 1u << 7,
        ConditionFrozen = 1u << 8,
        ConditionImmune = 1u << 9, // To crowd control.
        ConditionCrippled = 1u << 10,
        ConditionThrownByOwn = 1u << 11, // Knocked back by themselves.
        ConditionSilenced = 1u << 12,
        ConditionDisarmed = 1u << 13,
        ConditionBlinded = 1u << 14,
        ConditionInSmoke = 1u << 15, // In smoke of their own side.
        ConditionsKept = 1u << 31    // Older recordings have none of these.
    };

    // Bits 24-27 of the conditions, ETG_DEATH_REASON.
    constexpr int ConditionDeathShift = 24;
    constexpr std::uint32_t ConditionDeathMask = 0xf;

    enum class DeathReason : std::uint8_t {
        Normal = 0,
        Despawn = 1,
        DeployLimit = 2,
        Reconnect = 3,
        Frozen = 4,   // Shattered in ice.
        Executed = 5, // By Lex's ultimate.
        Eaten = 6,    // By Moji's.
        Devoured = 7  // By Yagorath's.
    };

    // respawnAt and ultReadyAt are recording-clock timestamps, 0 when inactive.
    struct PlayerStateRecord {
        float at;
        std::int16_t ammo;
        std::int16_t maxAmmo;
        std::uint16_t ult;
        std::uint16_t ultRequired;
        std::uint8_t stealth;
        std::uint8_t stun;
        std::uint8_t mount;
        std::uint8_t streak;
        std::uint32_t flags;
        float respawnAt;
        float ultReadyAt;
        std::uint32_t conditions;
    };

    // r_bUltimateIsReady stays set after the first respawn regardless of charge, so prefer charge when recorded.
    inline bool UltReady(const PlayerStateRecord& state) {
        return state.ultRequired > 0 ? state.ult >= state.ultRequired : (state.flags & StateUltReady) != 0;
    }

    enum AbilityFlag : std::uint8_t {
        AbilityActive = 1,         // Between Start and Stop/Interrupt.
        AbilityOpenEnded = 2,      // Refire time is open-ended; activeEnds is meaningless.
        AbilityCooldownAtLeast = 4 // Cooldown byte saturated; cooldownEnds is a lower bound.
    };

    struct AbilityRecord {
        float at;
        float cooldownStart;
        float cooldownEnds;
        float activeEnds;
        std::int32_t device;
        std::uint16_t uses;
        std::uint16_t cancelled;
        std::uint8_t charges;
        std::uint8_t flags;
        std::uint8_t mode;
        std::uint8_t code;
    };

    constexpr std::uint8_t NoStreamPlayer = 0xff;

    // Raw flash-ring entry in time order; packed preserves the raw word for newer decoders.
    struct FlashRecord {
        float at;
        std::uint32_t packed;
        float value;
        std::uint8_t player;
        std::uint8_t slot;
        std::uint8_t code;
        std::uint8_t mode;
    };

    // Hit, heal, or damage-received event. Flags hold low 7 ExtraDamageInfo bits plus CombatShieldHit.
    // On Hit records, requested holds the summon bot ID (SummonOf). On Healed records, device holds the bot ID of the
    // healer's summon that made the heal (recorded since 2026-11-28; 0 for the healer's own heals).
    struct CombatRecord {
        float at;
        float amount;
        float requested;
        float x;
        float y;
        float z;
        std::int32_t device;
        std::uint8_t source;
        std::uint8_t target;
        std::uint8_t code;
        std::uint8_t flags;
    };

    constexpr std::uint8_t CombatShieldHit = 0x80;

    // DATA_SET_BOTS ID of the summon that dealt a hit for its owner, 0 for owner's own hit.
    inline int SummonOf(const CombatRecord& hit) {
        return static_cast<int>(hit.requested);
    }

    // In EffectRecord::extra: its cause is no enemy of whoever is under it (UTgEffectGroup::IsBuff).
    constexpr std::int32_t EffectFromFriend = 1 << 24;

    // Active gameplay effect entry; endsAt and length are 0 when untimed. The top four bits of extra are the number its cause
    // has in the match (TgRepInfo_Player.r_nPlayerGameID), 0 for none.
    struct EffectRecord {
        std::int32_t group;
        float endsAt;
        float length;
        std::int32_t extra;
        std::uint8_t slot;
        std::uint8_t stacks;
        std::uint16_t reserved;
    };

    constexpr std::size_t EffectSlots = 16;

    // values holds r_Scores indexed by ESCORE_TYPE.
    struct ScoresRecord {
        float at;
        std::int32_t values[23];
        std::int32_t credits;
        std::int32_t earned;
        std::int32_t spent;
        std::int32_t xp;
        std::int32_t level;
        std::int32_t playerScore;
        std::int32_t ping;
    };

    // devices are weapon, ultimate, Q, F, and alt-fire.
    struct LoadoutRecord {
        float at;
        std::int32_t cards[5];
        std::uint8_t cardLevels[5];
        std::uint8_t itemRanks[4];
        std::uint8_t reserved[3];
        std::int32_t talent;
        std::int32_t items[4];
        std::int32_t devices[5];
    };

    // No talent, card or item: a player's replicated loadout reads empty once it goes away, as the match ends or they
    // leave.
    inline bool ReadsEmpty(const LoadoutRecord& record) {
        const auto none = [](std::span<const std::int32_t> devices) { return std::none_of(devices.begin(), devices.end(), [](std::int32_t device) { return device > 0; }); };
        return record.talent <= 0 && none(record.cards) && none(record.items);
    }

    // Without the empty readings at the end. The first reading always stays.
    inline std::span<const LoadoutRecord> HeldLoadouts(std::span<const LoadoutRecord> records) {
        std::size_t end = records.size();
        while (end > 1 && ReadsEmpty(records[end - 1]))
            --end;
        return records.first(end);
    }

    enum class MeterKind : std::uint8_t {
        None,
        Strix,   // Stealth juice.
        Koga,    // Stamina.
        Imani,   // Dragon time left (%), with 1 in meter2 while her next shot is free.
        Vora,    // Corruption stacks.
        Caspian, // In-hand stacks.
        Azaan,   // Ire.
        Furia,   // Holy wrath.
        Raum,    // Shard stacks, with spin-up in meter2.
        Khan,    // 1 while his shield is shot down.
        Tiberius // Throws left in his ultimate out of most, with the share of its time left in meter2.
    };

    struct MeterRecord {
        float at;
        float zoom;
        float accuracy;
        float combatTime;
        float meter;
        float meter2;
        std::uint8_t nonce;
        std::uint8_t kind;
        std::uint8_t most;
        std::uint8_t reserved;
    };

    enum MarkFlag : std::uint8_t {
        MarkWallsByOther = 1,
        MarkStealthByOther = 2,
        MarkByDruid = 4
    };

    struct MarksRecord {
        float at;
        std::uint16_t seenThroughWalls;
        std::uint16_t seenThroughStealth;
        std::uint8_t flags;
        std::uint8_t markedBy[13];
        std::uint8_t marked[5];
        std::uint8_t markedCounts[5];
        std::uint8_t champion[10];
        std::uint8_t championCounts[10];
    };

    enum SightFlag : std::uint8_t {
        SightVisibleThroughStealth = 1, // TGPIDX_VISIBLE_THROUGH_STEALTH.
        SightSeesThroughStealth = 2     // TGPIDX_SEE_THROUGH_STEALTH.
    };

    // Stealth reveal properties (softRevealFeet = TGPIDX_STEALTH_SOFT_REVEAL_DISTANCE in 16-unit feet).
    struct SightRecord {
        float at;
        float softRevealFeet;
        std::uint8_t flags;
        std::uint8_t reserved[3];
    };

    enum DeployableFlag : std::uint8_t {
        DeployableExact = 1, // Actor position; otherwise approximate info position (up to 0.5 s stale).
        DeployableDestroyed = 2,
        DeployableTeamOwned = 4,
        DeployableOwnerSeesOnMap = 8
    };

    // owner is a stream slot, team a team index (0xff for none); deployCentis is r_fTimeToDeploySecs * 100.
    struct DeployableRecord {
        std::int32_t id;
        std::int32_t type;
        float x;
        float y;
        float z;
        float endsAt;
        float lifespan;
        std::uint16_t health;
        std::uint16_t maxHealth;
        std::uint8_t owner;
        std::uint8_t team;
        std::uint8_t flags;
        std::uint8_t mapVisible;
        std::uint8_t icon;
        std::uint8_t state;
        std::uint16_t deployCentis;
    };

    // Component LocalToWorld transform in engine units and whole-degree rotator; all zeros if unread.
    struct MeshPlace {
        float x;
        float y;
        float z;
        float scale;
        std::int16_t yaw;
        std::int16_t pitch;
        std::int16_t roll;
        // Its Y scale over its X scale, in percent, as Inara's Impasse narrows its box to the pillars that fit. 0 in older files.
        std::int16_t widthPercent;
    };

    // Deployable meshes and non-player pawns. Records sharing a timestamp form one whole frame;
    // an empty frame is encoded as a single PieceKind::Empty record.
    enum class PieceKind : std::uint8_t {
        Empty = 0,
        Deployable = 1,
        Pet = 2,
        IllusionPawn = 3,
        Ethereal = 4
    };

    enum PieceFlag : std::uint8_t {
        PieceMeshRead = 1,
        PieceDead = 2
    };

    struct PieceRecord {
        float at;
        std::int32_t id;
        std::int32_t bot;
        std::int32_t skin;
        float x;
        float y;
        float z;
        float bornAt;
        std::int16_t yaw;
        std::int16_t pitch;
        std::uint16_t health;
        std::uint16_t maxHealth;
        std::uint8_t kind;
        std::uint8_t owner;
        std::uint8_t team;
        std::uint8_t flags;
        MeshPlace mesh;
    };

    // Client-shuffled Betty Hail of Bombs deployment points (TgDeploy_BombQueenBombBag.m_vDeployLocations).
    constexpr std::size_t BombBagBombs = 16;

    struct BombBagRecord {
        float at;
        std::int32_t bag;
        float focus[3];
        float speed;
        float fuse;
        float points[BombBagBombs][3];
    };

    // A place Tyra's fire burns at (TgDeploy_EffectSpots.r_EffectSpots), as it lights and each time it burns hotter.
    struct FireSpotRecord {
        float at;
        std::int32_t fire; // The deployable's ID.
        float x;
        float y;
        float z;
        float radius;
        std::int16_t yaw; // Whole degrees.
        std::int16_t pitch;
        std::int16_t roll;
        std::uint8_t spot;
        std::uint8_t heat;
    };

    inline std::span<const PieceRecord> PieceFrameAt(std::span<const PieceRecord> stream, float clock) {
        const auto* last = LastAt(stream, clock);
        return last ? Window(stream, last->at, last->at) : std::span<const PieceRecord>{};
    }

    inline std::span<const PieceRecord> PieceFrameAfter(std::span<const PieceRecord> stream, std::span<const PieceRecord> frame) {
        const auto next = frame.empty() ? stream.begin() : stream.begin() + (frame.data() + frame.size() - stream.data());
        return next == stream.end() ? std::span<const PieceRecord>{} : Window(stream, next->at, next->at);
    }

    struct TeamObjectiveRecord {
        std::int32_t team;
        std::int32_t score;
        float tickets;
        std::int32_t phaseTickets;
        float secondaryScore;
        std::int32_t scorePercent;
    };

    struct CapturePointRecord {
        float percent;
        std::uint8_t controlling;
        std::uint8_t contesting;
        std::uint8_t status;
        std::uint8_t count;
    };

    enum ObjectiveFlag : std::uint32_t {
        ObjectiveOvertime = 1u << 0,
        ObjectivePointOvertime = 1u << 1,
        ObjectiveSuddenDeath = 1u << 2,
        ObjectiveRoundEnding = 1u << 3,
        ObjectiveGatesOpen = 1u << 4,
        ObjectiveAttackerGatesOpen = 1u << 5,
        ObjectiveDefenderGatesOpen = 1u << 6,
        ObjectiveGatesOpenedOnce = 1u << 7,
        ObjectiveFirstRound = 1u << 8,
        ObjectiveCheckpoint1 = 1u << 9,
        ObjectiveCheckpoint2 = 1u << 10,
        ObjectiveMatchOver = 1u << 11,
        ObjectiveTeam0Surrendering = 1u << 12,
        ObjectiveTeam1Surrendering = 1u << 13
    };

    // Whole match objective state. Running timer *EndsAt fields hold recording-clock timestamps (0 if stopped).
    // potgAt uses game time; attackers/capturing are team indices (0xff for none); potgPlayer is a stream slot.
    struct ObjectiveRecord {
        float at;
        float clockEndsAt;
        float clockLeft;
        float clockLength;
        float secondEndsAt;
        float secondLeft;
        float secondLength;
        float pointOvertime;
        float payloadOvertime;
        float overtimeEndsAt;
        float roundElapsed;
        float roundLength;
        float payload;
        float checkpoint1;
        float checkpoint2;
        float pushDistance;
        float potgAt;
        std::int32_t potgLane;
        std::int32_t objectiveLeft;
        std::int32_t objectiveTotal;
        std::int32_t attackDefendLeft;
        std::int32_t checkpoints[2];
        TeamObjectiveRecord teams[2];
        CapturePointRecord points[4];
        std::uint32_t flags;
        std::uint8_t clockState;
        std::uint8_t secondState;
        std::uint8_t roundState;
        std::uint8_t phase;
        std::uint8_t gameType;
        std::uint8_t gameMode;
        std::uint8_t attackers;
        std::uint8_t capturing;
        std::uint8_t lastAttacker;
        std::uint8_t lastWinner;
        std::uint8_t pointCount;
        std::uint8_t potgPlayer;
    };

    // Local projectile ring entry: type is (word >> 4) & 15 (0 = spawn of instance word >> 8).
    struct ProjectileRecord {
        float at;
        float x;
        float y;
        float z;
        float vx;
        float vy;
        float vz;
        float dx;
        float dy;
        float dz;
        float generic1;
        float generic2;
        float dilation;
        std::int32_t word;
        std::int32_t fireMode;
        std::int32_t actor;
        std::int32_t request;
        std::uint8_t player;
        std::uint8_t actorType;
        std::uint8_t type;
        std::uint8_t reserved;
    };

    // Kill or assist (when assist != 0), with running killer total and victim death count.
    struct KillRecord {
        float at;
        std::uint8_t killer;
        std::uint8_t victim;
        std::uint8_t combo;
        std::uint8_t assist;
        std::uint16_t total;
        std::uint16_t deaths;
    };

    enum class NoteKind : std::uint8_t {
        Alert = 1,          // r_nAlertTextID on r_nAlertIncrement change.
        PersistentText = 2, // r_nPersistentTextID.
        Ping = 3,           // Client-local ping.
        Waypoint = 4,       // Client-local waypoint.
        Instruction = 5     // r_eCurrentGameModeInstruction.
    };

    struct NoteRecord {
        float at;
        float x;
        float y;
        float z;
        std::int32_t text;
        std::uint8_t player;
        std::uint8_t kind;
        std::uint8_t reserved[2];
    };

    // Equipped emote item/device IDs (r_nEquippedEmotes); 0 for empty slot.
    constexpr std::size_t EmoteSlots = 4;

    struct EmotesRecord {
        float at;
        std::int32_t items[EmoteSlots];
    };

    // What the game broke a player's idle with, at random (TgAnimNodeFidget). None where the idle goes on again.
    struct IdleMoveRecord {
        static constexpr std::uint8_t None = 0xff;

        float at;
        std::uint8_t move;        // Counted as the tree's children are.
        std::uint8_t firstPerson; // The hands' idle, the recording player's alone.
        std::uint8_t reserved[2];
    };

    // The uses each ability has left, by AbilityIndex (r_PlayerDeviceAmmo). 0 too for one that holds a single one.
    constexpr std::size_t ChargeSlots = 4;

    struct ChargesRecord {
        float at;
        std::array<std::uint8_t, ChargeSlots> left;
        std::uint16_t otherRounds; // In the second weapon, of slot 18, as Strix's pistol. 0 in older files.
        std::uint16_t reserved;
    };

    // What Imani, Saati, Fernando and Khan spend, and the most of it they hold.
    struct ManaRecord {
        float at;
        float mana;
        float most;
    };

    // Wwise audio call log. source numbers the game emitter within the match.
    enum class SoundKind : std::uint8_t {
        Post = 1,       // id = Wwise event hash, value = playing ID.
        End = 2,        // Emitter destroyed or stopped.
        Switch = 3,     // id = switch group hash, value = state hash.
        StopPlaying = 4 // id = playing ID.
    };

    enum SoundFlag : std::uint8_t {
        SoundGlobal = 1,
        SoundPlaced = 2
    };

    constexpr std::uint16_t NoSoundSource = 0xffff;

    struct SoundRecord {
        float at;
        float x;
        float y;
        float z;
        std::uint32_t id;
        std::uint32_t value;
        std::uint16_t source;
        std::uint8_t player;
        SoundKind kind;
        std::uint8_t flags;
        std::uint8_t reserved[3];
    };

    enum SoundSideFlag : std::uint8_t {
        SoundFirstPerson = 1, // First-person ("_1p") event heard only from the post player's view.
        SoundOwnScreen = 2    // Local UI ("ui_") or damage alert event heard only from the recording player's view.
    };

    // Companion entry for sound posts with perspective restrictions, ordered by sound index.
    struct SoundSideRecord {
        float at;
        std::uint32_t sound;
        std::uint32_t thirdPerson; // Third-person fallback event hash, or 0 if none.
        std::uint8_t flags;
        std::uint8_t reserved[3];
    };

    inline const SoundSideRecord* SideOf(std::span<const SoundSideRecord> sides, std::size_t sound) {
        const auto found = std::lower_bound(sides.begin(), sides.end(), sound, [](const SoundSideRecord& side, std::size_t index) { return side.sound < index; });
        return found != sides.end() && found->sound == sound ? std::to_address(found) : nullptr;
    }

    static_assert(sizeof(ListIndexRecord) == 12 && sizeof(VitalsRecord) == 16 && sizeof(PlayerStateRecord) == 32 && sizeof(AbilityRecord) == 28 && sizeof(FlashRecord) == 16 && sizeof(CombatRecord) == 32 && sizeof(EffectRecord) == 20 && sizeof(ScoresRecord) == 124 && sizeof(LoadoutRecord) == 76 && sizeof(MeterRecord) == 28 && sizeof(MarksRecord) == 52 && sizeof(SightRecord) == 12 &&
                  sizeof(DeployableRecord) == 40 && sizeof(TeamObjectiveRecord) == 24 && sizeof(CapturePointRecord) == 8 && sizeof(ObjectiveRecord) == 188 && sizeof(ProjectileRecord) == 72 && sizeof(KillRecord) == 12 && sizeof(NoteRecord) == 24 && sizeof(EmotesRecord) == 20 && sizeof(SoundRecord) == 32 && sizeof(SoundSideRecord) == 16 && sizeof(MeshPlace) == 24 && sizeof(PieceRecord) == 68 &&
                  sizeof(IdleMoveRecord) == 8 && sizeof(ChargesRecord) == 12 && sizeof(ManaRecord) == 12 && sizeof(FireSpotRecord) == 32);

    // Equip slots with dedicated ability streams: ultimate, Q, F, alt-fire, five cards, and talent.
    constexpr std::array<std::uint8_t, 10> AbilityEquipSlots = {2, 3, 4, 16, 5, 19, 20, 21, 22, 26};

    constexpr int AbilityIndex(unsigned equipSlot) {
        for (std::size_t index = 0; index < AbilityEquipSlots.size(); ++index) {
            if (AbilityEquipSlots[index] == equipSlot) return static_cast<int>(index);
        }
        return -1;
    }

    // Persisted stream type identifiers; never renumber existing entries.
    enum class StreamKind : std::uint8_t {
        Tracks = 1,
        Shots = 2,
        Vitals = 3,
        State = 4,
        Flash = 5,
        Combat = 6,
        EffectIndex = 7,
        Effects = 8,
        Loadout = 9,
        Scores = 10,
        Meters = 11,
        Marks = 12,
        Objective = 13,
        Kills = 14,
        Notes = 15,
        // One kind per AbilityEquipSlots entry so file slot numbers stay per-player.
        FirstAbility = 16,
        DeployableIndex = 26,
        Deployables = 27,
        Projectiles = 28,
        Emotes = 29,
        Sounds = 30,
        Pieces = 32,
        SoundSides = 33,
        Recoils = 34,
        Aims = 35,
        Pellets = 36,
        Sight = 37,
        BombBags = 38,
        OwnCamera = 39,
        OwnActions = 40,
        IdleMoves = 41,
        Charges = 42,
        Mana = 43,
        FireSpots = 44
    };

    static_assert(static_cast<std::size_t>(StreamKind::FirstAbility) + AbilityEquipSlots.size() <= static_cast<std::size_t>(StreamKind::DeployableIndex));

    constexpr StreamKind AbilityKind(std::size_t index) {
        return static_cast<StreamKind>(static_cast<std::size_t>(StreamKind::FirstAbility) + index);
    }

    constexpr std::size_t StreamPlayers = 16;

    struct PlayerStreams {
        Stream<TrackRecord> tracks;
        // Cumulative horizontal distance per track point (computed, never persisted).
        Stream<float> travelled;
        Stream<ShotRecord> shots;
        Stream<VitalsRecord> vitals;
        Stream<PlayerStateRecord> state;
        std::array<Stream<AbilityRecord>, AbilityEquipSlots.size()> abilities;
        Stream<ListIndexRecord> effectIndex;
        Stream<EffectRecord> effects;
        Stream<LoadoutRecord> loadout;
        Stream<ScoresRecord> scores;
        Stream<MeterRecord> meters;
        Stream<MarksRecord> marks;
        Stream<EmotesRecord> emotes;
        Stream<RecoilRecord> recoils;
        Stream<AimRecord> aims;
        Stream<PelletRecord> pellets;
        Stream<SightRecord> sight;
        Stream<IdleMoveRecord> idleMoves;
        Stream<ChargesRecord> charges;
        Stream<ManaRecord> mana;
    };

    class Streams {
    public:
        // Visits every stream as visit(kind, slot, stream). Index streams precede entry streams
        // so writers snapshotting in this order always cover every referenced entry.
        template<class Visit>
        void ForEach(Visit&& visit) {
            for (std::size_t slot = 0; slot < StreamPlayers; ++slot)
                ForEachOfPlayer(slot, visit);

            visit(StreamKind::Flash, std::size_t{0}, flash_);
            visit(StreamKind::Combat, std::size_t{0}, combat_);
            visit(StreamKind::Objective, std::size_t{0}, objective_);
            visit(StreamKind::Kills, std::size_t{0}, kills_);
            visit(StreamKind::Notes, std::size_t{0}, notes_);
            visit(StreamKind::DeployableIndex, std::size_t{0}, deployableIndex_);
            visit(StreamKind::Deployables, std::size_t{0}, deployables_);
            visit(StreamKind::Projectiles, std::size_t{0}, projectiles_);
            visit(StreamKind::Sounds, std::size_t{0}, sounds_);
            visit(StreamKind::SoundSides, std::size_t{0}, soundSides_);
            visit(StreamKind::Pieces, std::size_t{0}, pieces_);
            visit(StreamKind::BombBags, std::size_t{0}, bombBags_);
            visit(StreamKind::FireSpots, std::size_t{0}, fireSpots_);
            visit(StreamKind::OwnCamera, std::size_t{0}, ownCamera_);
            visit(StreamKind::OwnActions, std::size_t{0}, ownActions_);
        }

        static constexpr bool ForOnePlayer(StreamKind kind) {
            switch (kind) {
                case StreamKind::Flash:
                case StreamKind::Combat:
                case StreamKind::Objective:
                case StreamKind::Kills:
                case StreamKind::Notes:
                case StreamKind::DeployableIndex:
                case StreamKind::Deployables:
                case StreamKind::Projectiles:
                case StreamKind::Sounds:
                case StreamKind::SoundSides:
                case StreamKind::Pieces:
                case StreamKind::BombBags:
                case StreamKind::FireSpots:
                case StreamKind::OwnCamera:
                case StreamKind::OwnActions:
                    return false;
                default:
                    return true;
            }
        }

        template<class Visit>
        void ForEach(Visit&& visit) const {
            const_cast<Streams*>(this)->ForEach([&visit](StreamKind kind, std::size_t slot, auto& stream) { visit(kind, slot, std::as_const(stream)); });
        }

        // Reserves contiguous virtual memory for all streams. Live recordings (!everyOpen) commit
        // pages on demand; offline loads (everyOpen) commit exact sizes upfront.
        template<class Capacity>
        void Reserve(Capacity&& capacity, bool everyOpen = true) {
            std::size_t shared = 0;
            std::array<std::size_t, StreamPlayers> own{};
            ForEach([&](StreamKind kind, std::size_t slot, auto& stream) { (ForOnePlayer(kind) ? own[slot] : shared) += RoomBytes(stream, capacity(kind, slot)); });
            for (std::size_t slot = 0; slot < StreamPlayers; ++slot)
                own[slot] += RoomBytes(players_[slot].travelled, capacity(StreamKind::Tracks, slot));

            std::size_t total = shared;
            for (const auto bytes : own)
                total += bytes;

            auto* at = memory_.Reserve(total);
            if (!at) return;
            if (everyOpen && total > 0 && !memory_.Commit(at, total)) return;

            auto* sharedAt = at;
            std::array<std::byte*, StreamPlayers> playerAt{};
            at += shared;
            for (std::size_t slot = 0; slot < StreamPlayers; ++slot) {
                playerAt[slot] = at;
                at += own[slot];
            }

            ForEach([&](StreamKind kind, std::size_t slot, auto& stream) {
                const auto count = capacity(kind, slot);
                const auto bytes = RoomBytes(stream, count);
                using Record = typename decltype(stream.View())::value_type;
                const bool forOne = ForOnePlayer(kind);
                auto*& place = forOne ? playerAt[slot] : sharedAt;
                stream.Place({count ? reinterpret_cast<Record*>(place) : nullptr, count}, &memory_, everyOpen ? bytes : 0, everyOpen || !forOne);
                place += bytes;
            });

            for (std::size_t slot = 0; slot < StreamPlayers; ++slot) {
                const auto count = capacity(StreamKind::Tracks, slot);
                const auto bytes = RoomBytes(players_[slot].travelled, count);
                players_[slot].travelled.Place({count ? reinterpret_cast<float*>(playerAt[slot]) : nullptr, count}, &memory_, everyOpen ? bytes : 0, everyOpen);
            }
        }

        // Publishes travelled before tracks so readers never observe a track point without its distance.
        void PushTrack(int slot, const TrackRecord& point) {
            auto& player = Of(slot);
            if (!player.tracks.Room()) return;

            const auto points = player.tracks.View();
            float travelled = 0;
            if (!points.empty()) {
                travelled = player.travelled.View().back();
                if (point.at - points.back().at <= LongestTrackGap) travelled += std::hypot(point.x - points.back().x, point.y - points.back().y);
            }

            if (!player.travelled.Push(travelled)) return;
            player.tracks.Push(point);
        }

        void FillTravelled() {
            for (auto& player : players_) {
                const auto points = player.tracks.View();
                float travelled = 0;
                for (std::size_t index = 0; index < points.size(); ++index) {
                    if (index && points[index].at - points[index - 1].at <= LongestTrackGap) travelled += std::hypot(points[index].x - points[index - 1].x, points[index].y - points[index - 1].y);
                    player.travelled.Push(travelled);
                }
            }
        }

        // For a recording that fills as it is played: room for each player's own events up to the whole ring's, committed
        // as they come.
        void PlaceOwnFlash(std::size_t eachPlayer) {
            std::array<std::size_t, StreamPlayers> counts;
            counts.fill(eachPlayer);
            PlaceOwnFlash(counts, false);
        }

        // For a loaded recording: each player's own events out of the whole ring.
        void FillOwnFlash() {
            std::array<std::size_t, StreamPlayers> counts{};
            for (const FlashRecord& record : flash_.View())
                if (record.player < StreamPlayers) ++counts[record.player];
            PlaceOwnFlash(counts, true);
            if (!ownFlashPlaced_) return;
            for (const FlashRecord& record : flash_.View())
                if (record.player < StreamPlayers) ownFlash_[record.player].Push(record);
        }

        // Into the ring and the player's own events, the ring first, so that a player's events are always in the ring.
        void PushFlash(const FlashRecord& record) {
            if (!flash_.Push(record)) return;
            if (ownFlashPlaced_ && record.player < StreamPlayers) ownFlash_[record.player].Push(record);
        }

        // A stream slot's own events of the ring, in its order, while the recording has them apart (computed, never
        // persisted); the whole ring otherwise, whose other players' events every reader of one player's leaves out.
        std::span<const FlashRecord> OwnFlash(std::size_t slot) const {
            return ownFlashPlaced_ && slot < StreamPlayers ? ownFlash_[slot].View() : flash_.View();
        }

        // Game-thread slot allocation; returns -1 once all StreamPlayers slots are full.
        int SlotOf(int player) {
            const auto count = slotCount_.load(std::memory_order_relaxed);
            for (std::size_t slot = 0; slot < count; ++slot) {
                if (playerIds_[slot] == player) return static_cast<int>(slot);
            }
            if (count == StreamPlayers) return -1;

            OpenPlayer(count);
            playerIds_[count] = player;
            slotCount_.store(count + 1, std::memory_order_release);
            return static_cast<int>(count);
        }

        // Offline loader slot assignment; unpopulated slots remain 0.
        void PlaceSlot(std::size_t slot, int player) {
            playerIds_[slot] = player;
            slotCount_.store((std::max)(slotCount_.load(std::memory_order_relaxed), slot + 1), std::memory_order_release);
        }

        // A followed recording's slot, numbered as its writer numbered it. Slots it skipped open empty.
        void OpenSlot(std::size_t slot, int player) {
            auto count = slotCount_.load(std::memory_order_relaxed);
            if (slot >= StreamPlayers || slot < count) return;
            for (; count <= slot; ++count)
                OpenPlayer(count);
            playerIds_[slot] = player;
            slotCount_.store(count, std::memory_order_release);
        }

        std::span<const int> PlayerIds() const {
            return {playerIds_.data(), slotCount_.load(std::memory_order_acquire)};
        }

        // A slot can come out of a stranger's record. One past the players gets streams that are never placed: empty
        // to read, and refusing what is pushed.
        PlayerStreams& Of(int slot) {
            return static_cast<std::size_t>(slot) < StreamPlayers ? players_[static_cast<std::size_t>(slot)] : nobody_;
        }

        const PlayerStreams& Of(int slot) const {
            return static_cast<std::size_t>(slot) < StreamPlayers ? players_[static_cast<std::size_t>(slot)] : nobody_;
        }

        Stream<FlashRecord>& Flash() {
            return flash_;
        }

        const Stream<FlashRecord>& Flash() const {
            return flash_;
        }

        Stream<CombatRecord>& Combat() {
            return combat_;
        }

        const Stream<CombatRecord>& Combat() const {
            return combat_;
        }

        Stream<ObjectiveRecord>& Objective() {
            return objective_;
        }

        const Stream<ObjectiveRecord>& Objective() const {
            return objective_;
        }

        Stream<KillRecord>& Kills() {
            return kills_;
        }

        const Stream<KillRecord>& Kills() const {
            return kills_;
        }

        Stream<NoteRecord>& Notes() {
            return notes_;
        }

        const Stream<NoteRecord>& Notes() const {
            return notes_;
        }

        Stream<ListIndexRecord>& DeployableIndex() {
            return deployableIndex_;
        }

        const Stream<ListIndexRecord>& DeployableIndex() const {
            return deployableIndex_;
        }

        Stream<DeployableRecord>& Deployables() {
            return deployables_;
        }

        const Stream<DeployableRecord>& Deployables() const {
            return deployables_;
        }

        Stream<ProjectileRecord>& Projectiles() {
            return projectiles_;
        }

        const Stream<ProjectileRecord>& Projectiles() const {
            return projectiles_;
        }

        Stream<SoundRecord>& Sounds() {
            return sounds_;
        }

        const Stream<SoundRecord>& Sounds() const {
            return sounds_;
        }

        Stream<SoundSideRecord>& SoundSides() {
            return soundSides_;
        }

        const Stream<SoundSideRecord>& SoundSides() const {
            return soundSides_;
        }

        Stream<PieceRecord>& Pieces() {
            return pieces_;
        }

        const Stream<PieceRecord>& Pieces() const {
            return pieces_;
        }

        Stream<BombBagRecord>& BombBags() {
            return bombBags_;
        }

        const Stream<BombBagRecord>& BombBags() const {
            return bombBags_;
        }

        Stream<FireSpotRecord>& FireSpots() {
            return fireSpots_;
        }

        const Stream<FireSpotRecord>& FireSpots() const {
            return fireSpots_;
        }

        Stream<OwnCameraRecord>& OwnCamera() {
            return ownCamera_;
        }

        const Stream<OwnCameraRecord>& OwnCamera() const {
            return ownCamera_;
        }

        Stream<OwnActionRecord>& OwnActions() {
            return ownActions_;
        }

        const Stream<OwnActionRecord>& OwnActions() const {
            return ownActions_;
        }

    private:
        template<class Record>
        static std::size_t RoomBytes(const Stream<Record>&, std::size_t count) {
            static_assert(alignof(Record) <= 8);
            if (!count) return 0;
            constexpr std::size_t Page = 4096;
            return (count * sizeof(Record) + Page - 1) & ~(Page - 1);
        }

        template<class Visit>
        void ForEachOfPlayer(std::size_t slot, Visit& visit) {
            auto& player = players_[slot];
            visit(StreamKind::Tracks, slot, player.tracks);
            visit(StreamKind::Shots, slot, player.shots);
            visit(StreamKind::Vitals, slot, player.vitals);
            visit(StreamKind::State, slot, player.state);
            for (std::size_t index = 0; index < player.abilities.size(); ++index)
                visit(AbilityKind(index), slot, player.abilities[index]);
            visit(StreamKind::EffectIndex, slot, player.effectIndex);
            visit(StreamKind::Effects, slot, player.effects);
            visit(StreamKind::Loadout, slot, player.loadout);
            visit(StreamKind::Scores, slot, player.scores);
            visit(StreamKind::Meters, slot, player.meters);
            visit(StreamKind::Marks, slot, player.marks);
            visit(StreamKind::Emotes, slot, player.emotes);
            visit(StreamKind::Recoils, slot, player.recoils);
            visit(StreamKind::Aims, slot, player.aims);
            visit(StreamKind::Pellets, slot, player.pellets);
            visit(StreamKind::Sight, slot, player.sight);
            visit(StreamKind::IdleMoves, slot, player.idleMoves);
            visit(StreamKind::Charges, slot, player.charges);
            visit(StreamKind::Mana, slot, player.mana);
        }

        void OpenPlayer(std::size_t slot) {
            const auto open = [](StreamKind, std::size_t, auto& stream) { stream.Open(); };
            ForEachOfPlayer(slot, open);
            players_[slot].travelled.Open();
        }

        void PlaceOwnFlash(const std::array<std::size_t, StreamPlayers>& counts, bool commitNow) {
            std::size_t total = 0;
            for (std::size_t slot = 0; slot < StreamPlayers; ++slot)
                total += RoomBytes(ownFlash_[slot], counts[slot]);
            auto* at = ownFlashMemory_.Reserve(total);
            if (!at || (commitNow && !ownFlashMemory_.Commit(at, total))) return;
            for (std::size_t slot = 0; slot < StreamPlayers; ++slot) {
                const std::size_t bytes = RoomBytes(ownFlash_[slot], counts[slot]);
                ownFlash_[slot].Place({counts[slot] ? reinterpret_cast<FlashRecord*>(at) : nullptr, counts[slot]}, &ownFlashMemory_, commitNow ? bytes : 0);
                at += bytes;
            }
            ownFlashPlaced_ = true;
        }

        std::array<PlayerStreams, StreamPlayers> players_;
        PlayerStreams nobody_;
        Stream<FlashRecord> flash_;
        Stream<CombatRecord> combat_;
        Stream<ObjectiveRecord> objective_;
        Stream<KillRecord> kills_;
        Stream<NoteRecord> notes_;
        Stream<ListIndexRecord> deployableIndex_;
        Stream<DeployableRecord> deployables_;
        Stream<ProjectileRecord> projectiles_;
        Stream<SoundRecord> sounds_;
        Stream<SoundSideRecord> soundSides_;
        Stream<PieceRecord> pieces_;
        Stream<BombBagRecord> bombBags_;
        Stream<FireSpotRecord> fireSpots_;
        Stream<OwnCameraRecord> ownCamera_;
        Stream<OwnActionRecord> ownActions_;
        std::array<int, StreamPlayers> playerIds_{};
        std::atomic<std::size_t> slotCount_{0};
        StreamMemory memory_;
        std::array<Stream<FlashRecord>, StreamPlayers> ownFlash_;
        bool ownFlashPlaced_ = false;
        StreamMemory ownFlashMemory_;
    };
} // namespace MatchLedger
