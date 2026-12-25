#include "Model/MatchLedgerModel.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include "Anticheat/FlashEventLayout.h"
#include "Model/MatchLedgerDeviceLinks.h"

namespace MatchLedger {
    namespace {

        namespace Layout = LocalAnticheat::FlashEventLayout;

        static_assert(static_cast<int>(EventCode::Start) == Layout::kVerifiedStartFire && static_cast<int>(EventCode::Stop) == Layout::kVerifiedStopFire && static_cast<int>(EventCode::Cooldown) == Layout::kVerifiedCooldown && static_cast<int>(EventCode::CooldownComplete) == Layout::kVerifiedCooldownComplete && static_cast<int>(EventCode::Interrupt) == Layout::kVerifiedInterrupt &&
                      static_cast<int>(EventCode::InterruptAlternate) == Layout::kVerifiedInterruptAlternate);

        constexpr std::size_t MaximumSavedPoints = 64;
        constexpr std::size_t MaximumLives = 256;
        constexpr std::size_t MaximumTimelinePoints = 2000;
        constexpr std::size_t MaximumKillLog = 1024;
        constexpr std::size_t MaximumUltimates = 512;
        constexpr std::size_t MaximumWalkedCells = 8192;

        // Per-stream upper bounds sized past a one-hour heavy match (see docs/NativeTelemetry.md).
        constexpr std::size_t MaximumPlayerPoints = 36000;
        constexpr std::size_t MaximumPlayerShots = 12000;
        constexpr std::size_t MaximumPlayerVitals = 24000;
        constexpr std::size_t MaximumPlayerStates = 16000;
        constexpr std::size_t MaximumAbilityRecords = 6000;
        constexpr std::size_t MaximumCardRecords = 1000;
        constexpr std::size_t MaximumFlashEvents = 600000;
        constexpr std::size_t MaximumCombatEvents = 180000;
        constexpr std::size_t MaximumPlayerMeters = 7200;
        constexpr std::size_t MaximumPlayerMarks = 1000;
        constexpr std::size_t MaximumPlayerSights = 1000;
        constexpr std::size_t MaximumEffectLists = 3600;
        constexpr std::size_t MaximumEffectEntries = 14400;
        constexpr std::size_t MaximumPlayerLoadouts = 256;
        constexpr std::size_t MaximumPlayerScores = 2400;
        constexpr std::size_t MaximumObjectives = 7200;
        constexpr std::size_t MaximumKills = 4096;
        constexpr std::size_t MaximumNotes = 4096;
        constexpr std::size_t MaximumDeployableFrames = 7200;
        constexpr std::size_t MaximumDeployables = 36000;
        constexpr std::size_t MaximumProjectiles = 48000;
        constexpr std::size_t MaximumPieces = 50400;
        constexpr std::size_t MaximumBombBags = 520;
        constexpr std::size_t MaximumFireSpots = 24000;
        constexpr std::size_t MaximumPlayerEmotes = 64;
        constexpr std::size_t MaximumPlayerRecoils = MaximumPlayerShots;
        constexpr std::size_t MaximumPlayerPellets = MaximumPlayerShots;
        // An hour of the recording player's own aim, kept up to 250 times a second plus the ends of stillnesses.
        constexpr std::size_t MaximumPlayerAims = 288 * 3600;
        // An hour at more turns of the way a second than a fast fight has.
        constexpr std::size_t MaximumOwnCamera = 60 * 3600;
        constexpr std::size_t MaximumOwnActions = 36000;
        constexpr std::size_t MaximumPlayerIdleMoves = 2000;
        constexpr std::size_t MaximumPlayerCharges = 12000;
        constexpr std::size_t MaximumPlayerMana = 36000;
        constexpr std::size_t MaximumSounds = 400000;
        constexpr std::size_t MaximumSoundSides = 100000;
        constexpr std::size_t MaximumEventsInPoll = MaximumPlayers * RingSize;

        // Makoa's hook: the game sends one hit per throw that catches an enemy.
        constexpr int DredgeAnchor = 14181;

        constexpr double TimelineInterval = 5.0;
        constexpr double RespawnWithoutSeenDeath = 3.0;
        constexpr double RecapHitWindow = 5.0;
        constexpr double RecapLateEvents = 1.0;

        std::size_t StreamCapacity(StreamKind kind) {
            switch (kind) {
                case StreamKind::Tracks:
                    return MaximumPlayerPoints;
                case StreamKind::Shots:
                    return MaximumPlayerShots;
                case StreamKind::Vitals:
                    return MaximumPlayerVitals;
                case StreamKind::State:
                    return MaximumPlayerStates;
                case StreamKind::Flash:
                    return MaximumFlashEvents;
                case StreamKind::Combat:
                    return MaximumCombatEvents;
                case StreamKind::EffectIndex:
                    return MaximumEffectLists;
                case StreamKind::Effects:
                    return MaximumEffectEntries;
                case StreamKind::Loadout:
                    return MaximumPlayerLoadouts;
                case StreamKind::Scores:
                    return MaximumPlayerScores;
                case StreamKind::Meters:
                    return MaximumPlayerMeters;
                case StreamKind::Marks:
                    return MaximumPlayerMarks;
                case StreamKind::Sight:
                    return MaximumPlayerSights;
                case StreamKind::Objective:
                    return MaximumObjectives;
                case StreamKind::Kills:
                    return MaximumKills;
                case StreamKind::Notes:
                    return MaximumNotes;
                case StreamKind::DeployableIndex:
                    return MaximumDeployableFrames;
                case StreamKind::Deployables:
                    return MaximumDeployables;
                case StreamKind::Pieces:
                    return MaximumPieces;
                case StreamKind::BombBags:
                    return MaximumBombBags;
                case StreamKind::FireSpots:
                    return MaximumFireSpots;
                case StreamKind::Projectiles:
                    return MaximumProjectiles;
                case StreamKind::Emotes:
                    return MaximumPlayerEmotes;
                case StreamKind::Recoils:
                    return MaximumPlayerRecoils;
                case StreamKind::Aims:
                    return MaximumPlayerAims;
                case StreamKind::Pellets:
                    return MaximumPlayerPellets;
                case StreamKind::OwnCamera:
                    return MaximumOwnCamera;
                case StreamKind::OwnActions:
                    return MaximumOwnActions;
                case StreamKind::IdleMoves:
                    return MaximumPlayerIdleMoves;
                case StreamKind::Charges:
                    return MaximumPlayerCharges;
                case StreamKind::Mana:
                    return MaximumPlayerMana;
                case StreamKind::Sounds:
                    return MaximumSounds;
                case StreamKind::SoundSides:
                    return MaximumSoundSides;
                default:
                    return IsAbilityEquipSlot(AbilityEquipSlots[static_cast<std::size_t>(kind) - static_cast<std::size_t>(StreamKind::FirstAbility)]) ? MaximumAbilityRecords : MaximumCardRecords;
            }
        }

        bool ValidAmount(double amount) {
            return std::isfinite(amount) && amount > 0.0 && amount <= 10000000.0;
        }

        bool ValidPosition(Position p) {
            return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        }

        std::uint8_t AbilityTrackFlag(unsigned slot) {
            return slot == 2 ? TrackUltimate : slot == 3 ? TrackAbilityQ : slot == 4 ? TrackAbilityF : TrackAltFire;
        }

    } // namespace

    std::shared_ptr<Streams> NewLiveStreams() {
        auto streams = std::make_shared<Streams>();
        streams->Reserve([](StreamKind kind, std::size_t) { return StreamCapacity(kind); }, false);
        streams->PlaceOwnFlash(StreamCapacity(StreamKind::Flash));
        return streams;
    }

    std::size_t LiveStreamRoom(StreamKind kind) {
        return StreamCapacity(kind);
    }

    std::int64_t Scores::EstimatedDamageTaken() const {
        return static_cast<std::int64_t>((std::max)(0, damageTakenPerLife)) * (static_cast<std::int64_t>((std::max)(0, deaths)) + 1);
    }

    std::optional<double> Pair::AverageDamagePerKill() const {
        if (!kills) return std::nullopt;
        return damage / static_cast<double>(kills);
    }

    double Player::ActionsPerMinute() const {
        return observedSeconds > 0.0 ? 60.0 * static_cast<double>(primaryShots + abilities + reloads) / observedSeconds : 0.0;
    }

    const Player* Snapshot::LocalPlayer() const {
        for (const auto& [id, player] : players) {
            if (player.local) return &player;
        }
        return nullptr;
    }

    const PlayerStreams* Snapshot::StreamsOf(int player) const {
        if (!streams) return nullptr;
        const auto ids = streams->PlayerIds();
        const auto slot = std::find(ids.begin(), ids.end(), player);
        return slot == ids.end() ? nullptr : &streams->Of(static_cast<int>(slot - ids.begin()));
    }

    std::uint64_t Model::WalkedCellSet::Pack(WalkedCell cell) noexcept {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cell.x)) << 32) | static_cast<std::uint32_t>(cell.y);
    }

    std::size_t Model::WalkedCellSet::Hash(std::uint64_t x) noexcept {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        return static_cast<std::size_t>(x);
    }

    void Model::WalkedCellSet::Clear() {
        if (table_.empty()) {
            table_.resize(16384, 0);
        } else if (count_ > 0) {
            std::fill(table_.begin(), table_.end(), 0);
        }

        count_ = 0;
        hasZero_ = false;
    }

    bool Model::WalkedCellSet::Insert(WalkedCell cell) {
        const std::uint64_t key = Pack(cell);
        if (key == 0) {
            if (hasZero_) return false;
            hasZero_ = true;
            return true;
        }
        if (table_.empty()) table_.resize(16384, 0);

        const std::size_t mask = table_.size() - 1;
        std::size_t slot = Hash(key) & mask;
        while (table_[slot] != 0) {
            if (table_[slot] == key) return false;
            slot = (slot + 1) & mask;
        }
        if (count_ >= MaximumWalkedCells) return false;

        table_[slot] = key;
        ++count_;
        return true;
    }

    bool Model::WalkedCellSet::Contains(WalkedCell cell) const {
        const std::uint64_t key = Pack(cell);
        if (key == 0) return hasZero_;
        if (table_.empty() || !count_) return false;

        const std::size_t mask = table_.size() - 1;
        std::size_t slot = Hash(key) & mask;
        while (table_[slot] != 0) {
            if (table_[slot] == key) return true;
            slot = (slot + 1) & mask;
        }
        return false;
    }

    Model::PlayerTrackState* Model::FindTrackState(int id) {
        for (std::size_t i = 0; i < playerStateCount_; ++i) {
            if (playerStates_[i].id == id) return &playerStates_[i];
        }
        return nullptr;
    }

    Model::PlayerTrackState& Model::GetTrackState(int id) {
        if (auto* existing = FindTrackState(id)) return *existing;
        if (playerStateCount_ < playerStates_.size()) {
            auto& entry = playerStates_[playerStateCount_++];
            entry = {};
            entry.id = id;
            return entry;
        }
        return playerStates_.back();
    }

    void Model::Begin(std::uint64_t session, std::string map, bool replay, int gameSeconds, std::string saveFile, Keeping keeping) {
        data_ = {};
        playerStateCount_ = 0;
        nextTimelinePoint_ = 0.0;
        recentHits_ = {};
        nextRecentHit_ = 0;
        lifeHealing_.clear();
        lifeHealing_.reserve(16);
        healSources_.Clear();
        pendingHeals_.clear();
        walkedCells_.Clear();
        shownCells_.Clear();
        walkedInOrder_.clear();
        walkedInOrder_.reserve(1024);
        newShots_.clear();
        newFlash_.clear();
        newCombat_.clear();
        newKills_.clear();
        newShots_.reserve(MaximumEventsInPoll);
        newFlash_.reserve(MaximumEventsInPoll);
        newCombat_.reserve(MaximumEventsInPoll);
        nextTrackSample_ = 0.0;
        recorded_ = {};
        changedStates_ = 0;
        respawnedSlots_ = 0;
        keeping_ = keeping;
        nextObjectiveRead_ = 0.0;
        nextDeployablesRead_ = 0.0;
        objective_ = {};
        gatesOpenedOnce_ = false;
        persistentText_ = 0;
        alertText_ = 0;
        alertIncrement_ = 0;
        pointOvertimeSteps_ = 0;
        payloadOvertimeSteps_ = 0;
        deployableCount_ = 0;
        pieceCount_ = 0;

        streams_ = std::make_shared<Streams>();
        // Following a match for its stats still numbers its players by their streams, which then hold nothing.
        const auto room = [keeping](StreamKind kind, std::size_t) -> std::size_t {
            const bool watched = keeping == Keeping::Watching && (kind == StreamKind::Tracks || kind == StreamKind::Shots);
            return keeping == Keeping::Recording || watched ? StreamCapacity(kind) : 0;
        };
        streams_->Reserve(room, false);
        if (keeping == Keeping::Recording) streams_->PlaceOwnFlash(StreamCapacity(StreamKind::Flash));
        if (keeping != Keeping::Stats) data_.streams = streams_;
        data_.wholeMatch = true;
        if (keeping == Keeping::Recording) data_.streamsFile = saveFile;
        data_.saveFile = std::move(saveFile);
        data_.session = session;
        data_.map = std::move(map);
        data_.active = true;
        data_.replay = replay;
        data_.lateStart = gameSeconds > 5;
        data_.gameSeconds = gameSeconds;
    }

    void Model::Finish(std::int64_t finishedAt, bool completed) {
        if (data_.active) {
            ResolveHeals(std::numeric_limits<double>::infinity());
            data_.finishedAt = finishedAt;
            data_.completed = completed;
            data_.walked = std::move(walkedInOrder_);
        }

        data_.active = false;
        data_.recap = {};
        data_.betweenRounds = false;
        data_.beforeFirstRound = false;
    }

    void Model::SetPractice(bool practice, const Calibration& calibration) {
        data_.practice = practice;
        data_.calibration = practice ? calibration : Calibration{};
    }

    void Model::SetAim(int shooter, std::span<const std::pair<int, AimCounts>> targets) {
        const auto player = data_.players.find(shooter);
        if (player == data_.players.end()) return;

        player->second.aim = {};
        for (const auto& [target, counts] : targets) {
            if (!data_.players.contains(target)) continue;
            data_.pairs[{shooter, target}].aim = counts;
            player->second.aim += counts;
        }
    }

    bool Model::SetOutcome(int winningTeam, std::span<const std::pair<int, int>> teamScores) {
        if (!data_.session || (winningTeam < 0 && teamScores.empty())) return false;
        const int winner = winningTeam >= 0 ? winningTeam : data_.winningTeam;

        bool scoresSame = true;
        if (!teamScores.empty()) {
            if (teamScores.size() != data_.teamScores.size()) {
                scoresSame = false;
            } else {
                for (const auto& [team, remaining] : teamScores) {
                    const auto it = data_.teamScores.find(team);
                    if (it == data_.teamScores.end() || it->second != remaining) {
                        scoresSame = false;
                        break;
                    }
                }
            }
        }
        if (winner == data_.winningTeam && scoresSame) return false;

        // A team's score is points still needed, so a drop records a scored point.
        if (!teamScores.empty()) {
            for (const auto& [team, remaining] : teamScores) {
                const auto before = data_.teamScores.find(team);
                if (before == data_.teamScores.end()) continue;
                for (int point = remaining; point < before->second && data_.points.size() < MaximumSavedPoints; ++point) {
                    data_.points.push_back({data_.seconds, team});
                }
            }
            data_.teamScores.clear();
            for (const auto& [team, remaining] : teamScores) {
                data_.teamScores[team] = remaining;
            }
        }

        data_.winningTeam = winner;
        return true;
    }

    void Model::SetTime(double seconds, double timeRate, int gameSeconds) {
        if (data_.active && std::isfinite(seconds) && seconds >= data_.seconds) data_.seconds = seconds;
        data_.timeRate = std::isfinite(timeRate) ? std::clamp(timeRate, 0.0, 4.0) : 1.0;
        data_.gameSeconds = gameSeconds;
    }

    Player* Model::Upsert(int id) {
        if (id == 0) return nullptr;
        auto found = data_.players.find(id);
        if (found != data_.players.end()) return &found->second;
        if (data_.players.size() >= MaximumPlayers) return nullptr;

        auto& player = data_.players[id];
        player.id = id;
        return &player;
    }

    void Model::BreakObservation(int id) {
        if (auto* state = FindTrackState(id)) state->cursor = {};
    }

    // Hide enemy-only walked cells during live play until Finish so they cannot reveal positions.
    void Model::AddWalkedCell(const Player& player, const WalkedCell& cell) {
        if (walkedInOrder_.size() < MaximumWalkedCells && walkedCells_.Insert(cell)) walkedInOrder_.push_back(cell);
        if (!walkedCells_.Contains(cell)) return;

        const Player* const local = data_.LocalPlayer();
        const bool shown = data_.replay || (local && player.team >= 0 && player.team == local->team);
        if (shown && shownCells_.Insert(cell)) data_.walked.push_back(cell);
    }

    ReadRange Model::Observe(const Sample& s) {
        ReadRange result;
        auto found = data_.players.find(s.player);
        if (!data_.active || found == data_.players.end() || !std::isfinite(s.time)) return result;

        auto& player = found->second;
        auto& state = GetTrackState(s.player);
        auto& cursor = state.cursor;
        const auto previous = cursor.previous;
        const double dt = s.time - previous.time;
        const bool continuous = cursor.known && dt > 0.0 && dt <= 0.5;
        if (continuous) player.observedSeconds += dt;

        const bool samePawn = cursor.ringKnown && s.pawn != 0 && s.pawn == previous.pawn && s.pawnId == previous.pawnId;
        // Respawn revives the same pawn and flashes ability devices without real uses.
        cursor.respawnedThisPoll = s.alive && !previous.alive;
        if (cursor.respawnedThisPoll) {
            if (const int slot = streams_->SlotOf(s.player); slot >= 0) respawnedSlots_ |= 1u << slot;
        }

        if (samePawn && continuous && s.alive && previous.alive && ValidPosition(s.position) && ValidPosition(previous.position)) {
            player.aliveSeconds += dt;
            const WalkedCell cell{static_cast<int>(std::floor(s.position.x / WalkedCellSize)), static_cast<int>(std::floor(s.position.y / WalkedCellSize))};
            auto& last = state.lastCell;
            if (cell.x != last.x || cell.y != last.y) {
                last = cell;
                AddWalkedCell(player, cell);
            }

            const double dx = s.position.x - previous.position.x;
            const double dy = s.position.y - previous.position.y;
            const double dz = s.position.z - previous.position.z;
            const double horizontal = std::sqrt(dx * dx + dy * dy);
            const double distance = std::sqrt(horizontal * horizontal + dz * dz);
            if (distance <= 12000.0 * dt + 100.0) {
                player.distance += distance;
                player.horizontalDistance += horizontal;
            } else {
                ++player.discontinuities;
            }
        }

        const bool validRing = s.pawn && s.pawnId > 0 && s.queueIndex >= -1 && s.firstValid >= 0 && static_cast<std::int64_t>(s.firstValid) <= static_cast<std::int64_t>(s.queueIndex) + 1;
        if (!validRing || !samePawn || s.queueIndex < previous.queueIndex || dt < 0.0) {
            cursor.cycles = {};
            ++player.baselines;
        } else if (s.queueIndex > previous.queueIndex) {
            const std::int64_t desired = static_cast<std::int64_t>(previous.queueIndex) + 1;
            result.first = (std::max)({desired, static_cast<std::int64_t>(s.firstValid), static_cast<std::int64_t>(s.queueIndex) - RingSize + 1, std::int64_t{0}});
            result.last = s.queueIndex;
            player.dropped += static_cast<std::uint64_t>(result.first - desired);
            if (result.first > desired) cursor.cycles = {};

            for (std::size_t slot = 0; slot < EquipSlots; ++slot) {
                if (s.devices[slot] != previous.devices[slot]) {
                    result.changedDevices |= std::uint64_t{1} << slot;
                    cursor.cycles[slot] = {};
                }
            }
        }

        cursor.known = true;
        cursor.ringKnown = validRing;
        cursor.previous = s;
        return result;
    }

    void Model::Consume(int id, const Event& e) {
        auto it = data_.players.find(id);
        if (!data_.active || it == data_.players.end()) return;

        auto& player = it->second;
        const auto code = static_cast<EventCode>((e.packed >> 16) & 0xffu);
        if (e.summon && code != EventCode::Hit) return;

        ++player.events;
        const unsigned slot = e.packed & 0xffu;
        auto other = data_.players.find(e.targetPlayer);
        RecordEvent(id, e, other != data_.players.end());
        if (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti || code == EventCode::Cooldown || code == EventCode::Start) healSources_.Use(id, slot, e.at);
        if (code == EventCode::Start) {
            const bool ally = other != data_.players.end() && e.targetPlayer != id && other->second.team >= 0 && other->second.team == player.team;
            healSources_.Cast(id, slot, e.at, ally ? e.targetPlayer : 0);
        }
        if (code == EventCode::KillOrAssist) healSources_.KillOrAssist(id, e.at);
        if (e.repeat) return;

        if (code == EventCode::DamageReceived) {
            player.damageReceived += e.packed & 0xffffu;
            return;
        }

        if (code == EventCode::Hit || code == EventCode::Healed) {
            if (code == EventCode::Healed && other != data_.players.end() && e.targetPlayer != id && ValidAmount(e.requested) && std::isfinite(e.amount) && e.requested > e.amount) {
                other->second.overhealing += e.requested - (std::max)(0.0, e.amount);
            }
            if (e.amount == 0.0) return;
            if (!ValidAmount(e.amount)) {
                ++player.invalid;
                return;
            }
            if (code == EventCode::Healed) player.healingReceived += e.amount;
            if (code == EventCode::Hit && e.shield) player.damageToShields += e.amount;
            if (other == data_.players.end()) {
                ++player.unresolved;
                return;
            }

            if (code == EventCode::Hit) {
                auto& pair = data_.pairs[{id, e.targetPlayer}];
                pair.damage += e.amount;
                player.damageDealt += e.amount;
                const int summoned = e.summon ? DeviceLinks::SummonAbilitySlot(e.summon) : 0;
                const int ability = summoned ? summoned : DeviceLinks::AbilitySlot(e.device, static_cast<int>((e.packed >> 8) & 0xffu), static_cast<int>(slot));
                if (ability >= 0 && ability < EquipSlots && e.targetPlayer != id) {
                    player.damageByAbility[static_cast<std::size_t>(ability)] += e.amount;
                    pair.damageByAbility[static_cast<std::size_t>(ability)] += e.amount;
                }
                if (other->second.local && e.targetPlayer != id) {
                    recentHits_[nextRecentHit_] = {data_.seconds, e.amount, id, ability};
                    nextRecentHit_ = (nextRecentHit_ + 1) % recentHits_.size();
                }
                const bool enemy = e.targetPlayer != id && (player.team < 0 || other->second.team != player.team);
                if (!e.summon && slot == 1 && e.device > 0 && enemy) CountPrimaryHit(player, id, e.at);
                if (!e.summon && e.device == DredgeAnchor && enemy) ++player.hookHits;
            } else {
                // 0x35 belongs to the recipient; targetPlayer is the healer.
                data_.pairs[{e.targetPlayer, id}].healing += e.amount;
                other->second.healingDone += e.amount;
                healSources_.Healed(e.targetPlayer, id, e.at, e.requested);
                // Like the game's healing score, by source counts healing on others only.
                if (e.targetPlayer != id) pendingHeals_.push_back({e.targetPlayer, id, e.at, e.requested, e.amount, e.healerBot});
                if (id == e.targetPlayer) {
                    player.selfHealing += e.amount;
                } else if (player.local) {
                    bool foundHealer = false;
                    for (auto& [healerId, healed] : lifeHealing_) {
                        if (healerId == e.targetPlayer) {
                            healed += e.amount;
                            foundHealer = true;
                            break;
                        }
                    }
                    if (!foundHealer && lifeHealing_.size() < MaximumPlayers) lifeHealing_.emplace_back(e.targetPlayer, e.amount);
                }
            }
            return;
        }

        if (code == EventCode::KillOrAssist) {
            if (other == data_.players.end()) {
                ++player.unresolved;
                return;
            }
            auto& pair = data_.pairs[{id, e.targetPlayer}];
            if (slot != 0) {
                ++pair.kills;
                auto& victimState = GetTrackState(e.targetPlayer);
                auto& victim = victimState.life;
                victim.lastKiller = id;
                victim.lastKillAt = data_.seconds;
                auto& lives = other->second.lives;
                if (victim.waiting && !lives.empty() && !lives.back().killer) lives.back().killer = id;
                if (data_.killLog.size() < MaximumKillLog) {
                    data_.killLog.push_back({data_.seconds, id, e.targetPlayer, victimState.cursor.known ? victimState.cursor.previous.position : Position{}});
                }
            } else {
                ++pair.assists;
            }
            return;
        }

        if (slot >= EquipSlots) return;

        const bool fire = code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti;
        if (e.device <= 0) {
            if ((slot == 1 || IsAbilityEquipSlot(slot)) && (fire || code == EventCode::Start || code == EventCode::Cooldown || code == EventCode::Reload)) ++player.unresolved;
            return;
        }

        auto& cursor = GetTrackState(id).cursor;
        if (slot == 1 && fire) {
            ++player.primaryShots;
            cursor.actionsSinceTrack |= TrackFired;
        }
        if (slot == 1 && code == EventCode::Reload) {
            ++player.reloads;
            cursor.actionsSinceTrack |= TrackReloaded;
        }

        const int abilityIndex = AbilityIndex(slot);
        if (abilityIndex < 0) return;

        const bool counts = IsAbilityEquipSlot(slot);
        auto& cycle = cursor.cycles[slot];
        if (cycle.device != e.device) cycle = {e.device};

        bool used = false;
        bool cancelled = false;
        constexpr double PulseGap = 1.0;
        const bool nextPulse = slot == 2 && cycle.counted && data_.seconds - cycle.firedAt < PulseGap;
        if (code == EventCode::Start && nextPulse) {
            cycle.firedAt = data_.seconds;
        } else if (code == EventCode::Start) {
            if (counts) ++player.abilityAttempts;
            cycle.counted = false;
            cycle.cooldown = false;
            cycle.attempt = true;
        } else if ((fire || code == EventCode::Cooldown) && !cursor.respawnedThisPoll) {
            if (fire) cycle.firedAt = data_.seconds;
            if (!cycle.counted && !cycle.cooldown) {
                used = true;
                if (counts) {
                    ++player.abilities;
                    ++player.abilityUses[slot];
                    cursor.actionsSinceTrack |= AbilityTrackFlag(slot);
                    if (slot == 2 && data_.ultimates.size() < MaximumUltimates) data_.ultimates.push_back({data_.seconds, id});
                }
                cycle.counted = true;
            }
            if (code == EventCode::Cooldown) cycle.cooldown = true;
        } else if (code == EventCode::CooldownComplete) {
            cycle = {e.device};
        } else if (code == EventCode::Interrupt || code == EventCode::InterruptAlternate) {
            cancelled = cycle.attempt && !cycle.counted;
            cycle = {e.device};
        }

        if (used && e.device == DredgeAnchor) ++player.hookThrows;
        RecordAbility(id, abilityIndex, e, used, cancelled);
    }

    void Model::TrackLife(Player& player, PlayerTrackState& state) {
        const double now = data_.seconds;
        auto& cursor = state.life;
        const bool alive = state.cursor.known && state.cursor.previous.alive;
        const auto open = [&] {
            if (player.lives.size() < MaximumLives) player.lives.push_back({now, now});
            cursor.waiting = false;
        };

        if (!cursor.known) {
            cursor.known = true;
            cursor.kills = player.scores.kills;
            cursor.deaths = player.scores.deaths;
            cursor.waiting = true;
            cursor.sawDead = true;
        }

        if (player.scores.deaths > cursor.deaths) {
            if (!cursor.waiting && !player.lives.empty()) {
                auto& life = player.lives.back();
                life.end = now;
                if (cursor.lastKiller && now - cursor.lastKillAt < 5.0) life.killer = cursor.lastKiller;
            }
            cursor.waiting = true;
            cursor.sawDead = false;
            cursor.closedAt = now;
        }

        cursor.deaths = player.scores.deaths;

        if (cursor.waiting) {
            cursor.sawDead = cursor.sawDead || !alive;
            if (alive && (cursor.sawDead || now - cursor.closedAt > RespawnWithoutSeenDeath)) open();
        } else if (!player.lives.empty()) {
            player.lives.back().end = now;
        }

        if (player.scores.kills > cursor.kills && !player.lives.empty()) player.lives.back().kills += player.scores.kills - cursor.kills;
        cursor.kills = player.scores.kills;
    }

    TeamTotals Model::CurrentTotals() const {
        TeamTotals totals;
        for (const auto& [id, player] : data_.players) {
            const int side = player.team == data_.timelineTeams[0] ? 0 : player.team == data_.timelineTeams[1] ? 1 : -1;
            if (side < 0) continue;
            totals.kills[side] += player.scores.kills;
            totals.damage[side] += player.scores.damage;
            totals.healing[side] += player.scores.healing;
            totals.shielding[side] += player.scores.shielding;
        }
        return totals;
    }

    void Model::SetRoundState(bool roundEnding, bool gatesOpen, bool gatesOpenedOnce, float setupLeft) {
        if (!data_.active) return;
        data_.setupLeft = setupLeft;
        gatesOpenedOnce_ = gatesOpenedOnce_ || gatesOpenedOnce || gatesOpen;
        data_.beforeFirstRound = !gatesOpenedOnce_;

        const bool between = gatesOpenedOnce_ && (roundEnding || !gatesOpen);
        if (between == data_.betweenRounds) return;
        data_.betweenRounds = between;
        if (!between) data_.roundStart = CurrentTotals();
    }

    void Model::SetLocalDead(bool dead) {
        if (!data_.active || dead == data_.recap.active) return;
        if (!dead) {
            data_.recap = {};
            lifeHealing_.clear();
            return;
        }

        auto& recap = data_.recap;
        recap.active = true;
        recap.diedAt = data_.seconds;
        const Player* const local = data_.LocalPlayer();
        if (local && !local->lives.empty()) {
            recap.lifeSeconds = data_.seconds - local->lives.back().start;
            recap.lifeKills = local->lives.back().kills;
        }
        for (const auto& [healer, amount] : lifeHealing_) {
            if (amount <= recap.topHealing) continue;
            recap.topHealer = healer;
            recap.topHealing = amount;
        }
    }

    void Model::UpdateRecap() {
        auto& recap = data_.recap;
        if (!recap.active) return;

        recap.hits.clear();
        for (const auto& hit : recentHits_) {
            if (hit.amount <= 0.0 || hit.at < recap.diedAt - RecapHitWindow || hit.at > recap.diedAt + RecapLateEvents) continue;
            const int slot = hit.slot == 1 || (hit.slot >= 0 && IsAbilityEquipSlot(static_cast<unsigned>(hit.slot))) ? hit.slot : 0;
            const auto same = std::find_if(recap.hits.begin(), recap.hits.end(), [&](const RecapHit& entry) { return entry.attacker == hit.attacker && entry.slot == slot; });
            if (same != recap.hits.end()) {
                same->amount += hit.amount;
            } else {
                recap.hits.push_back({hit.attacker, slot, hit.amount});
            }
        }

        std::stable_sort(recap.hits.begin(), recap.hits.end(), [](const RecapHit& a, const RecapHit& b) { return a.amount > b.amount; });

        const Player* const local = data_.LocalPlayer();
        if (!local) return;
        const auto* state = FindTrackState(local->id);
        if (state && state->life.lastKiller && std::abs(state->life.lastKillAt - recap.diedAt) <= RecapHitWindow) recap.killer = state->life.lastKiller;
    }

    void Model::AddPrimaryVolley(int player, double at, unsigned projectiles, bool instant) {
        auto& state = GetTrackState(player);
        if (state.volleyCount == state.volleys.size()) {
            std::move(state.volleys.begin() + 1, state.volleys.end(), state.volleys.begin());
            --state.volleyCount;
        }

        state.volleys[state.volleyCount++] = {at, 0.0, (std::max)(projectiles, 1u), 0, instant};
    }

    void Model::CountPrimaryHit(Player& player, int id, double at) {
        constexpr double LandingSeconds = 0.15;
        auto* state = FindTrackState(id);
        if (!state || !state->volleyCount) return;

        const auto end = state->volleys.begin() + static_cast<std::ptrdiff_t>(state->volleyCount);
        const auto kept = std::remove_if(state->volleys.begin(), end, [at](const Volley& v) { return at - v.firedAt > (v.instant ? 1.0 : 10.0); });
        state->volleyCount = static_cast<std::size_t>(kept - state->volleys.begin());

        const auto activeEnd = state->volleys.begin() + static_cast<std::ptrdiff_t>(state->volleyCount);
        auto landing = activeEnd;
        for (auto v = state->volleys.begin(); v != activeEnd; ++v) {
            if (v->hits && at - v->firstHitAt <= LandingSeconds) landing = v;
        }

        // Hit rate counts volleys, so a volley's later hits only keep it from taking the next one's.
        if (landing != activeEnd && landing->hits < landing->projectiles) {
            ++landing->hits;
            return;
        }

        const auto unhit = std::find_if(landing == activeEnd ? state->volleys.begin() : std::next(landing), activeEnd, [](const Volley& v) { return !v.hits; });
        if (unhit == activeEnd) return;
        unhit->hits = 1;
        unhit->firstHitAt = at;
        ++player.primaryHits;
    }

    void Model::Track() {
        if (!data_.active) return;
        ResolveHeals(data_.seconds - HealSources::LateUse);
        for (auto& [id, player] : data_.players) {
            TrackLife(player, GetTrackState(id));
        }

        UpdateRecap();
        FileNewShots();
        FileRecords();
        SampleTracks();

        if (data_.seconds < nextTimelinePoint_ || data_.timeline.size() >= MaximumTimelinePoints) return;

        if (data_.timelineTeams[1] < 0) {
            std::array<int, 2> teams{-1, -1};
            for (const auto& [id, player] : data_.players) {
                if (player.team < 0 || player.team == teams[0] || player.team == teams[1]) continue;
                if (teams[0] < 0 || player.team < teams[0]) {
                    teams[1] = teams[0];
                    teams[0] = player.team;
                } else if (teams[1] < 0 || player.team < teams[1]) {
                    teams[1] = player.team;
                }
            }
            if (teams[1] < 0) return;
            data_.timelineTeams = teams;
        }

        TimelinePoint point{data_.seconds};
        for (const auto& [id, player] : data_.players) {
            const int side = player.team == data_.timelineTeams[0] ? 0 : player.team == data_.timelineTeams[1] ? 1 : -1;
            if (side < 0) continue;
            point.damage[side] += player.scores.damage;
            point.kills[side] += player.scores.kills;
        }

        data_.timeline.push_back(point);
        nextTimelinePoint_ = data_.seconds + TimelineInterval;
    }

    void Model::ResolveHeals(double upTo) {
        std::size_t kept = 0;
        for (const auto& heal : pendingHeals_) {
            if (heal.at > upTo) {
                pendingHeals_[kept++] = heal;
                continue;
            }

            const auto healer = data_.players.find(heal.healer);
            if (healer == data_.players.end()) continue;
            const auto* state = FindTrackState(heal.healer);
            const std::span<const int> equipped = state ? std::span<const int>(state->cursor.previous.devices) : std::span<const int>();
            HealSources::Heal resolving{heal.healer, heal.recipient, heal.at, heal.requested, heal.healerBot};
            // The recipient's effects as last read, which a watched replay's are not.
            std::array<int, EffectSlots> groups{};
            if (const int slot = streams_->SlotOf(heal.recipient); KeepsStats() && slot >= 0) {
                const auto& list = recorded_[static_cast<std::size_t>(slot)].effects;
                for (std::size_t i = 0; i < EffectSlots; ++i)
                    groups[i] = list[i].group;
                resolving.recipientEffects = std::span<const int>(groups);
            }
            healer->second.healingBySource.Add(healSources_.Resolve(resolving, equipped), heal.amount);
        }
        pendingHeals_.resize(kept);
    }

    void HealingBySource::Add(const HealSources::Resolution& resolution, double amount) {
        if (resolution.slot <= 0 || resolution.slot >= EquipSlots) return;
        likeliest[static_cast<std::size_t>(resolution.slot)] += amount;
        if (!resolution.alternatives) return;

        unsure[static_cast<std::size_t>(resolution.slot)] += amount;
        for (std::size_t slot = 0; slot < EquipSlots; ++slot)
            if (resolution.alternatives & (std::uint64_t{1} << slot)) couldAdd[slot] += amount;
    }

    const char* CheatLabel(CheatKind kind, bool shortForm) {
        switch (kind) {
            case CheatKind::SelfHeal:
                return shortForm ? "Self heal" : "Self heal cheat";
            case CheatKind::Healing:
                return shortForm ? "Healing" : "Healing cheat";
            case CheatKind::Cooldown:
                return shortForm ? "Cooldown" : "Cooldown cheat";
            case CheatKind::Ammo:
                return shortForm ? "Ammo" : "Ammo cheat";
            case CheatKind::Shield:
                return shortForm ? "Shield" : "Shield cheat";
            case CheatKind::DamageReduction:
                return shortForm ? "Less damage" : "Damage reduction cheat";
            case CheatKind::UltimateCharge:
                return shortForm ? "Ultimate" : "Ultimate charge cheat";
            case CheatKind::Speed:
                return shortForm ? "Speed" : "Speed cheat";
            case CheatKind::Damage:
                return shortForm ? "Damage" : "Damage cheat";
            case CheatKind::Aim:
                return shortForm ? "Aim" : "Aim cheat";
            case CheatKind::Respawn:
                return shortForm ? "Respawn" : "Respawn cheat";
            case CheatKind::Other:
                return shortForm ? "Other" : "Other cheat";
            case CheatKind::Spread:
            case CheatKind::Ability:
                break;
        }
        return shortForm ? "Ability" : "Ability cheat";
    }

} // namespace MatchLedger
