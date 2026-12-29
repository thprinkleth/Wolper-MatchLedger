#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Model/MatchLedgerAim.h"
#include "Model/MatchLedgerHealSources.h"
#include "Model/MatchLedgerStreams.h"

namespace MatchLedger {
    constexpr std::size_t MaximumPlayers = 64;
    constexpr int RingSize = 32;
    constexpr int EquipSlots = 49;
    constexpr int ScoreSlots = 23;
    // Measured in the Shooting Range: 800 engine units covered 50 range markers of ~0.22 m each.
    constexpr double MetresPerUnit = 50 * 0.22 / 800;

    // Event byte values verified in docs/NativeTelemetry.md.
    enum class EventCode : unsigned {
        Targeting = 0x01, // The same as a player takes aim with an ability and as they stop.
        BuildUp = 0x02,
        Fire = 0x03,
        Hit = 0x04,
        Cooldown = 0x05,
        CooldownComplete = 0x06,
        Interrupt = 0x07,
        Stop = 0x08,
        FireNoSim = 0x11,
        Start = 0x12,
        FireMulti = 0x14,
        InterruptAlternate = 0x18,
        KillOrAssist = 0x19,
        Teleport = 0x30,      // TgPawn.PlayTeleportFx, its type in the slot: odd as the player leaves a place, even as they come out.
        SpecialEffect = 0x32, // One of the player's own, its number in the slot: 6 a jump, 7 a jump in the air, 8 a landing, 9 out of a portal.
        Healed = 0x35,
        Generic1 = 0x50, // What the device's own class makes of it (TgDeviceForm.Generic1).
        DamageReceived = 0x55,
        Reload = 0x58,
        PawnGeneric1 = 0x59, // What the champion's own pawn script makes of it (TgPawn.PawnGeneric1Flashed).
        PawnGeneric2 = 0x5a
    };

    struct Scores {
        int damage = 0;
        int healing = 0;
        int shielding = 0;
        int kills = 0;
        int deaths = 0;
        int assists = 0;
        int damageTakenPerLife = 0;
        int objective = 0;
        int soloKills = 0;

        std::int64_t EstimatedDamageTaken() const;
    };

    struct Life {
        double start = 0;
        double end = 0;
        int kills = 0;
        int killer = 0; // Player ID, 0 when unknown.
    };

    struct PointScored {
        double at = 0;
        int team = -1;
    };

    // Team totals sampled periodically in Snapshot::timelineTeams order.
    struct TimelinePoint {
        double at = 0;
        std::array<int, 2> damage{};
        std::array<int, 2> kills{};
    };

    struct Pair {
        double damage = 0;
        double healing = 0;
        std::uint64_t kills = 0;
        std::uint64_t assists = 0;
        AimCounts aim; // Source's primary fire aimed at recipient.
        // As Player::damageByAbility.
        std::array<double, EquipSlots> damageByAbility{};

        std::optional<double> AverageDamagePerKill() const;
    };

    enum class Detection {
        Unavailable,
        NoUnusualActivity,
        Suspicious,
        Cheater
    };

    // Persisted by numeric value; do not reorder existing entries.
    enum class CheatKind {
        Ability,
        SelfHeal,
        Healing,
        Cooldown,
        Ammo,
        Shield,
        DamageReduction,
        UltimateCharge,
        Speed,
        Damage,
        Aim,
        Respawn,
        // Retired; older saves' spread findings are dropped on load.
        Spread,
        Other
    };

    constexpr int CheatKinds = static_cast<int>(CheatKind::Other) + 1;

    const char* CheatLabel(CheatKind kind, bool shortForm = false);

    struct CheatFinding {
        CheatKind kind = CheatKind::Ability;
        Detection level = Detection::Suspicious;
        int device = 0; // Device ID, or 0 for aim/respawn findings.

        bool operator==(const CheatFinding&) const = default;
    };

    struct CombatStats {
        Detection detection = Detection::Unavailable;
        std::vector<CheatFinding> findings; // One per kind, worst first.

        bool operator==(const CombatStats&) const = default;
    };

    struct Position {
        double x = 0;
        double y = 0;
        double z = 0;

        bool operator==(const Position&) const = default;
    };

    struct KillEvent {
        double at = 0;
        int killer = 0;
        int victim = 0;
        Position where;
    };

    struct UltimateUse {
        double at = 0;
        int player = 0;
    };

    constexpr double FightGapSeconds = 12;

    // Action bits recorded since the previous track sample (except TrackFalling, which is instantaneous).
    enum TrackFlag : std::uint8_t {
        TrackFalling = 1,
        TrackFired = 2,
        TrackReloaded = 4,
        TrackUltimate = 8,
        TrackAbilityQ = 16,
        TrackAbilityF = 32,
        TrackAltFire = 64
    };

    // Upper track flag bits encoding animation state at the sample moment.
    constexpr std::uint32_t TrackActiveUltimate = 1u << 8;
    constexpr std::uint32_t TrackActiveQ = 1u << 9;
    constexpr std::uint32_t TrackActiveF = 1u << 10;
    constexpr std::uint32_t TrackActiveAlt = 1u << 11;
    constexpr int TrackPostureShift = 12;
    constexpr int TrackPhysicsShift = 17;
    constexpr int TrackPolymorphShift = 22;
    constexpr std::uint32_t TrackPostureMask = 0x1f;
    constexpr std::uint32_t TrackPhysicsMask = 0x1f;
    constexpr std::uint32_t TrackPolymorphMask = 0x3;
    // The point is of a pawn the player possesses in place of their champion's, as Imani's dragon. Recorded since 2026-11-27.
    constexpr std::uint32_t TrackAvatar = 1u << 24;
    static_assert((TrackPolymorphMask << TrackPolymorphShift) < TrackAvatar);

    constexpr std::uint32_t TrackPostureGenericFire1 = 6;
    constexpr std::uint32_t TrackPostureGenericFire2 = 7;
    constexpr std::uint32_t TrackPostureMounted = 12;
    constexpr std::uint32_t TrackPostureStasis = 13;
    constexpr std::uint32_t TrackPostureScared = 17;
    constexpr std::uint32_t TrackPostureStunned = 18;
    constexpr std::uint32_t TrackPosturePulled = 19;
    constexpr std::uint32_t TrackPostureFearLift = 20;

    // Living player position and facing (whole degrees, -180 to 180).
    struct TrackPoint {
        float at = 0;
        int player = 0;
        float x = 0;
        float y = 0;
        float z = 0;
        std::int16_t yaw = 0;
        std::int16_t pitch = 0;
        std::uint32_t flags = 0;
    };

    static_assert(sizeof(TrackPoint) == 28);

    // Primary fire endpoint (impact point for instant weapons; range endpoint along aim for projectiles).
    struct ShotEvent {
        float at = 0;
        int player = 0;
        float x = 0;
        float y = 0;
        float z = 0;
        int device = 0;
        int mode = 0;
    };

    static_assert(sizeof(ShotEvent) == 28);

    // Converts legacy text-save track and shot lists into Streams.
    std::unique_ptr<const Streams> StreamsFromLists(std::span<const TrackPoint> tracks, std::span<const ShotEvent> shots);

    // Room for a whole match's streams, committed as they fill, as a match being recorded has: for a match followed
    // from someone else's live stream.
    std::shared_ptr<Streams> NewLiveStreams();
    // How many records one of those streams holds.
    std::size_t LiveStreamRoom(StreamKind kind);

    struct WalkedCell {
        int x = 0;
        int y = 0;

        bool operator<(const WalkedCell& other) const {
            return x != other.x ? x < other.x : y < other.y;
        }
    };

    constexpr double WalkedCellSize = 300;

    struct RecapHit {
        int attacker = 0;
        int slot = 0;
        double amount = 0;
    };

    // Transient death recap for the local player (not persisted).
    struct DeathRecap {
        bool active = false;
        double diedAt = 0;
        double lifeSeconds = 0;
        int killer = 0;
        int lifeKills = 0;
        std::vector<RecapHit> hits;
        int topHealer = 0;
        double topHealing = 0;
    };

    // Healing done on others, as the game's healing score counts it, by the equip slot of its source (HealSources),
    // passives at slot 13 and items at 8. Each source's share lies between likeliest - unsure and likeliest + couldAdd.
    struct HealingBySource {
        std::array<double, EquipSlots> likeliest{};
        // The part of likeliest that another open source fits about as well.
        std::array<double, EquipSlots> unsure{};
        // Unsure heals put to another source that this one fits about as well.
        std::array<double, EquipSlots> couldAdd{};

        void Add(const HealSources::Resolution& resolution, double amount);
    };

    struct TeamTotals {
        std::array<int, 2> kills{};
        std::array<int, 2> damage{};
        std::array<int, 2> healing{};
        std::array<int, 2> shielding{};
    };

    // The shop's four slots as a match ended: each item, 0 for an empty slot, and its level.
    struct ShopSlots {
        std::array<int, 4> items{};
        std::array<int, 4> levels{};

        bool Empty() const {
            return items == std::array<int, 4>{};
        }

        // A slot counts once its item is bought.
        static ShopSlots Of(const LoadoutRecord& record) {
            ShopSlots shop;
            for (std::size_t slot = 0; slot < shop.items.size(); ++slot) {
                if (record.items[slot] <= 0 || record.itemRanks[slot] == 0) continue;
                shop.items[slot] = record.items[slot];
                shop.levels[slot] = record.itemRanks[slot];
            }
            return shop;
        }
    };

    struct Player {
        // Positive IDs are account IDs; negative IDs are locally assigned; 0 is unresolved.
        int id = 0;
        int team = -1;
        // Where the game's top bar has them among their side, from 1; 0 when it isn't known.
        int teamPlace = 0;
        // The server's number for those who queued together, a player on their own included; 0 when it isn't known.
        int queueGroup = 0;
        std::string name;
        std::string champion;
        std::string loadoutName; // What the recording player calls their loadout. Nobody else's is known.
        bool local = false;
        double eyeHeight = 0;
        int profile = 0;
        int skin = 0;
        int weaponSkin = 0;
        int mountSkin = 0;
        int deathStamp = 0; // The skin of the stamp the game leaves where they kill someone, 0 when not recorded.
        int deathCard = 0;  // The item of the card shown to whoever they kill, 0 when not recorded.
        int voicePref = 0;
        int title = 0;
        int level = 0;
        Scores scores;
        CombatStats combat;
        AimCounts aim;
        AimHabits habits;
        std::uint32_t earlyRespawns = 0;
        double observedSeconds = 0;
        double aliveSeconds = 0;
        double distance = 0;
        double horizontalDistance = 0;
        double damageDealt = 0;
        double damageReceived = 0;
        double healingDone = 0;
        double healingReceived = 0;
        double selfHealing = 0;
        std::uint64_t primaryShots = 0;
        std::uint64_t abilities = 0;
        std::uint64_t abilityAttempts = 0;
        std::uint64_t reloads = 0;
        std::uint64_t instantShots = 0;
        std::uint64_t projectileShots = 0;
        std::uint64_t primaryHits = 0; // Of primaryShots, a volley of pellets once.
        std::uint64_t hookThrows = 0;
        std::uint64_t hookHits = 0;
        std::array<std::uint64_t, EquipSlots> abilityUses{};
        std::array<double, EquipSlots> damageByAbility{};
        HealingBySource healingBySource;
        double damageToShields = 0;
        double overhealing = 0;
        std::vector<Life> lives;
        std::array<int, ScoreSlots> rawScores{};
        // As a saved summary holds them, so History shows them without the recording, whose loadout stream has them otherwise.
        ShopSlots shop;
        std::uint64_t events = 0;
        std::uint64_t dropped = 0;
        std::uint64_t unresolved = 0;
        std::uint64_t discontinuities = 0;
        std::uint64_t invalid = 0;
        std::uint64_t baselines = 0;

        bool ProjectileWeapon() const {
            return projectileShots > instantShots;
        }

        double ActionsPerMinute() const;

        double DistanceMetres() const {
            return distance * MetresPerUnit;
        }

        double HorizontalMetres() const {
            return horizontalDistance * MetresPerUnit;
        }
    };

    // Raw local champion measurements in the Shooting Range.
    struct Calibration {
        bool valid = false;
        double collisionHeight = 0;
        double collisionRadius = 0;
        double eyeHeight = 0;
        double groundSpeed = 0;
        double speed = 0;
        double lastJump = 0;
    };

    struct Snapshot {
        std::uint64_t session = 0;
        std::uint32_t matchId = 0;
        bool active = false;
        bool replay = false;
        bool byServer = false; // Recorded by the match server: everyone's aim is exact, and all is in it from the tick it happened.
        bool lateStart = false;
        std::int64_t finishedAt = 0; // UTC Unix seconds.
        bool completed = false;      // True only when the game ended the match.
        int winningTeam = -1;
        std::map<int, int> teamScores;
        std::vector<PointScored> points;
        std::array<int, 2> timelineTeams{-1, -1};
        std::vector<TimelinePoint> timeline;
        std::vector<KillEvent> killLog;
        std::vector<UltimateUse> ultimates;
        std::vector<WalkedCell> walked; // Local team only while active.
        std::shared_ptr<const Streams> streams;
        bool wholeMatch = false;
        // The file in the matches folder that holds this match, and the same again where its recording is in there too.
        std::string saveFile;
        std::string streamsFile;
        // Followed from someone's live stream and not over yet: seconds grows as it arrives, already as far behind
        // the match as its streamer chose.
        bool following = false;
        // Came from someone's live stream, over or not: all of it is what they sent, not what this game saw.
        bool followed = false;

        // Live overlay state (not persisted).
        DeathRecap recap;
        bool betweenRounds = false;
        bool beforeFirstRound = false;
        float setupLeft = 0;
        TeamTotals roundStart;
        bool practice = false;
        Calibration calibration;

        std::string map;
        double seconds = 0;
        double timeRate = 1;
        int gameSeconds = 0;
        std::map<int, Player> players;
        // Directed: source -> recipient.
        std::map<std::pair<int, int>, Pair> pairs;

        const PlayerStreams* StreamsOf(int player) const;
        const Player* LocalPlayer() const;
    };

    struct Sample {
        int player = 0;
        std::uintptr_t pawn = 0;
        int pawnId = 0;
        double time = 0;
        Position position;
        int yaw = 0;
        int pitch = 0; // Engine rotation units.
        bool alive = false;
        bool falling = false;
        std::uint32_t state = 0; // Track bits above TrackFlag byte.
        int queueIndex = -1;
        int firstValid = 0;
        std::array<int, EquipSlots> devices{};
    };

    struct ReadRange {
        std::int64_t first = 0;
        std::int64_t last = -1;
        std::uint64_t changedDevices = 0;
    };

    struct Event {
        std::uint32_t packed = 0;
        int targetPlayer = 0;
        double amount = 0;
        double requested = 0;
        int device = 0;
        double at = 0;
        float value = 0;
        std::uint32_t info = 0;
        Position where;
        bool repeat = false;
        bool shield = false;
        int summon = 0;    // DATA_SET_BOTS ID for summon hits.
        int healerBot = 0; // DATA_SET_BOTS ID when the healer's summon made a heal.
    };

    struct PawnReading {
        int health = 0;
        int maxAmmo = 0;
        float maxHealth = 0;
        float shield = 0;
        float maxShield = 0;
        float armor = 0;
        float mana = 0;
        float maxMana = 0;
        std::uint8_t stealth = 0;
        std::uint8_t stun = 0;
        std::uint8_t mount = 0;
        std::uint32_t flags = 0;      // Within StatePawnFlags.
        std::uint32_t conditions = 0; // PlayerStateRecord's.
        std::array<std::int32_t, EmoteSlots> emotes{};
    };

    struct InfoReading {
        int ult = 0;
        int ultRequired = 0;
        int streak = 0;
        int maxArmor = 0;
        int ammo = 0;
        float respawnIn = 0;
        float ultReadyIn = 0;
        std::uint32_t flags = 0; // Within StateInfoFlags.
    };

    // Mirrors the engine's active effect array entry layout.
    struct EffectEntry {
        int group;
        std::uint8_t stacks;
        std::uint8_t padding[3];
        float timeRemaining;
        int extra;
    };

    using EffectList = std::array<EffectEntry, EffectSlots>;

    struct StatusReading {
        MeterRecord meters{};
        MarksRecord marks{};
        SightRecord sight{};
    };

    constexpr std::size_t PingSlots = 4;

    struct PingReading {
        float startedAt;
        float x;
        float y;
        float z;
        int type;
        bool pinging;
    };

    struct SlowInfoReading {
        LoadoutRecord loadout{};
        int credits = 0;
        int earned = 0;
        int spent = 0;
        int xp = 0;
        int level = 0;
        int playerScore = 0;
        int ping = 0;
        int instruction = 0;
        std::array<PingReading, PingSlots> pings{};
        float waypoint[3]{};
    };

    struct ObjectiveReading {
        ObjectiveRecord record{};
        int potgPawn = 0;
        int persistentText = 0;
        int alertText = 0;
        int alertIncrement = 0;
        int pointOvertimeSteps = 0;
        int payloadOvertimeSteps = 0;
    };

    constexpr std::size_t MaximumDeployablesInFrame = 64;
    constexpr std::size_t MaximumPetsInFrame = 16;
    constexpr std::size_t MaximumPiecesInFrame = MaximumDeployablesInFrame + MaximumPetsInFrame;

    // What a match is followed for.
    enum class Keeping {
        Recording, // All of it.
        Stats,     // What its totals are made of. The snapshot has no streams.
        Watching   // A replay of the game's own, never saved: tracks and shots alone.
    };

    class Model {
    public:
        void Begin(std::uint64_t session, std::string map, bool replay, int gameSeconds, std::string saveFile = {}, Keeping keeping = Keeping::Recording);
        void Finish(std::int64_t finishedAt = 0, bool completed = false);
        bool SetOutcome(int winningTeam, std::span<const std::pair<int, int>> teamScores = {});
        void SetPractice(bool practice, const Calibration& calibration);

        void SetMatchId(std::uint32_t id) {
            data_.matchId = id;
        }

        void SetAim(int shooter, std::span<const std::pair<int, AimCounts>> targets);
        void SetTime(double seconds, double timeRate, int gameSeconds);
        Player* Upsert(int id);
        ReadRange Observe(const Sample& sample);
        void Consume(int player, const Event& event);
        void AddShot(int player, double at, const Position& end, int device, int mode, unsigned slot = 1, bool clientEnd = false);
        void AddPrimaryVolley(int player, double at, unsigned projectiles, bool instant);
        void AddRecoil(int player, RecoilRecord kick);
        void AddPellets(int player, PelletRecord volley);
        void AddAim(int player, AimRecord aim);
        void AddOwnCamera(OwnCameraRecord view);
        void AddOwnAction(OwnActionRecord action);
        // As IdleMoveRecord's move, each time it is looked at.
        void SetIdleMove(int player, bool firstPerson, std::uint8_t move);
        void SetCharges(int player, ChargesRecord charges);

        bool PawnReadDue(int player);
        bool InfoReadDue(int player);
        void SetPawnReading(int player, const PawnReading& reading);
        void SetInfoReading(int player, const InfoReading& reading);

        bool EffectsReadDue(int player);
        bool StatusReadDue(int player);
        bool SlowInfoReadDue(int player);
        bool ObjectiveReadDue();
        bool DeployablesReadDue();
        void SetEffects(int player, const EffectList& list);
        void SetStatus(int player, StatusReading reading);
        void SetSlowInfo(int player, const SlowInfoReading& reading);
        void SetObjective(ObjectiveReading reading);
        void SetDeployables(std::span<const DeployableRecord> frame);
        void SetPieces(std::span<const PieceRecord> frame);
        void AddProjectile(ProjectileRecord record);
        void AddBombBag(BombBagRecord record);
        void AddFireSpot(FireSpotRecord record);
        void AddSound(SoundRecord record, std::uint8_t sideFlags = 0, std::uint32_t thirdPerson = 0);

        std::uint8_t StreamSlot(int player);

        bool KeepsStreams() const {
            return keeping_ == Keeping::Recording;
        }

        // Whether the reads are due that the totals need beyond the events: effects, items and summons.
        bool KeepsStats() const {
            return keeping_ != Keeping::Watching;
        }

        void BreakObservation(int player);
        void Track();
        void SetLocalDead(bool dead);
        void SetRoundState(bool roundEnding, bool gatesOpen, bool gatesOpenedOnce, float setupLeft);

        const Snapshot& View() const {
            return data_;
        }

    private:
        struct AbilityCycle {
            int device = 0;
            bool counted = false;
            bool cooldown = false;
            bool attempt = false;
            double firedAt = 0;
        };

        struct Cursor {
            bool known = false;
            bool ringKnown = false;
            bool respawnedThisPoll = false;
            int streamSlot = -1;
            Sample previous;
            std::array<AbilityCycle, EquipSlots> cycles{};
            std::uint8_t actionsSinceTrack = 0;
        };

        struct LifeCursor {
            bool known = false;
            bool waiting = false;
            bool sawDead = false;
            int kills = 0;
            int deaths = 0;
            int lastKiller = 0;
            double lastKillAt = 0;
            double closedAt = 0;
        };

        struct RecentHit {
            double at = 0;
            double amount = 0;
            int attacker = 0;
            int slot = 0;
        };

        struct PendingShot {
            ShotEvent shot;
            std::uint8_t slot = 0;
            std::uint8_t flags = 0;
        };

        struct PendingHeal {
            int healer = 0;
            int recipient = 0;
            double at = 0;
            double requested = 0;
            double amount = 0;
            int healerBot = 0;
        };

        struct Volley {
            double firedAt = 0;
            double firstHitAt = 0;
            unsigned projectiles = 1;
            unsigned hits = 0;
            bool instant = false;
        };

        struct PlayerTrackState {
            int id = 0;
            Cursor cursor{};
            LifeCursor life{};
            WalkedCell lastCell{};
            std::array<Volley, 32> volleys{};
            std::size_t volleyCount = 0;
        };

        class WalkedCellSet {
        public:
            static constexpr std::size_t Capacity = 8192;

            void Clear();
            bool Insert(WalkedCell cell);
            bool Contains(WalkedCell cell) const;

        private:
            static std::uint64_t Pack(WalkedCell cell) noexcept;
            static std::size_t Hash(std::uint64_t key) noexcept;

            std::vector<std::uint64_t> table_;
            std::size_t count_ = 0;
            bool hasZero_ = false;
        };

        // Per-stream-slot last-written values and polling grids (preserved across cursor resets).
        struct Recorded {
            double nextPawnRead = 0;
            double nextInfoRead = 0;
            double nextEffectsRead = 0;
            double nextStatusRead = 0;
            double nextSlowRead = 0;
            double nextScores = 0;
            VitalsRecord vitals{};
            bool hasVitals = false;
            std::uint16_t maxArmor = 0;
            PlayerStateRecord state{};
            std::array<std::int32_t, EmoteSlots> emotes{};
            std::array<AbilityRecord, AbilityEquipSlots.size()> abilities{};
            EffectList effects{};
            std::array<float, EffectSlots> effectEnds{};
            MeterRecord meters{};
            MarksRecord marks{};
            SightRecord sight{};
            LoadoutRecord loadout{};
            ScoresRecord scores{};
            ScoresRecord scoresRead{};
            bool hasScores = false;
            std::array<int, 3> scoredKillsDeathsAssists{};
            std::array<float, PingSlots> pingStarts{};
            std::array<float, 3> waypoint{};
            int instruction = 0;
            std::uint16_t kills = 0;
            std::uint16_t assists = 0;
            std::uint16_t deaths = 0;
        };

        PlayerTrackState* FindTrackState(int id);
        PlayerTrackState& GetTrackState(int id);
        void ReserveStreams(bool keepStreams);
        void AddWalkedCell(const Player& player, const WalkedCell& cell);
        void TrackLife(Player& player, PlayerTrackState& state);
        void UpdateRecap();
        void SampleTracks();
        void FileNewShots();
        void FileRecords();
        void FileKills();
        void FileScores();
        void AddNote(NoteKind kind, std::uint8_t player, int text, float x = 0, float y = 0, float z = 0);
        void RecordEvent(int player, const Event& event, bool targetKnown);
        void CountPrimaryHit(Player& player, int id, double at);
        void RecordAbility(int player, int index, const Event& event, bool used, bool cancelled);
        // Puts heals up to that time to their sources, once the uses flashed just after them are in too.
        void ResolveHeals(double upTo);
        TeamTotals CurrentTotals() const;

        Snapshot data_;
        std::array<PlayerTrackState, MaximumPlayers> playerStates_{};
        std::size_t playerStateCount_ = 0;
        double nextTimelinePoint_ = 0;
        std::array<RecentHit, 64> recentHits_{};
        std::size_t nextRecentHit_ = 0;
        std::vector<std::pair<int, double>> lifeHealing_;
        HealSources healSources_;
        std::vector<PendingHeal> pendingHeals_;
        WalkedCellSet walkedCells_;
        WalkedCellSet shownCells_;
        std::vector<WalkedCell> walkedInOrder_;
        std::shared_ptr<Streams> streams_;
        std::vector<PendingShot> newShots_;
        std::vector<FlashRecord> newFlash_;
        std::vector<CombatRecord> newCombat_;
        std::vector<KillRecord> newKills_;
        double nextTrackSample_ = 0;
        std::array<Recorded, StreamPlayers> recorded_{};
        std::uint32_t changedStates_ = 0;
        std::uint32_t respawnedSlots_ = 0;
        Keeping keeping_ = Keeping::Recording;
        double nextObjectiveRead_ = 0;
        double nextDeployablesRead_ = 0;
        ObjectiveRecord objective_{};
        // Payload opens gates per side and never sets the engine's opened-once bit, so latch it here.
        bool gatesOpenedOnce_ = false;
        int persistentText_ = 0;
        int alertText_ = 0;
        int alertIncrement_ = 0;
        int pointOvertimeSteps_ = 0;
        int payloadOvertimeSteps_ = 0;
        std::array<DeployableRecord, MaximumDeployablesInFrame> deployables_{};
        std::size_t deployableCount_ = 0;
        std::array<PieceRecord, MaximumPiecesInFrame> pieces_{};
        std::size_t pieceCount_ = 0;
    };
} // namespace MatchLedger
