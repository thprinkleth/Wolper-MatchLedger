#include "Model/MatchLedgerModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <span>
#include <utility>
#include <vector>
#include "Anticheat/FlashEventLayout.h"
#include "Support/MatchLedgerMath.h"
#include "Support/MatchLedgerReadAhead.h"

namespace MatchLedger {
    namespace {

        namespace Layout = LocalAnticheat::FlashEventLayout;

        constexpr double TrackInterval = 0.1;
        constexpr double InfoReadInterval = 0.25;
        constexpr double EffectsReadInterval = 0.2;
        constexpr double StatusReadInterval = 0.25;
        constexpr double SlowInfoInterval = 1.0;
        constexpr double ScoresInterval = 2.0;
        constexpr double ObjectiveReadInterval = 0.25;
        constexpr double DeployablesReadInterval = 0.5;
        constexpr float OpenEndedRefire = 999.0f;

        bool ValidPosition(Position p) {
            return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        }

        std::int16_t SignedRotationDegrees(int rotation) {
            return static_cast<std::int16_t>(std::lround(static_cast<std::int16_t>(rotation & 0xffff) * (360.0 / 65536.0)));
        }

        std::uint16_t Unsigned16(double value) {
            if (!std::isfinite(value) || value <= 0.0) return 0;
            return value >= 65535.0 ? std::uint16_t{65535} : static_cast<std::uint16_t>(std::lround(value));
        }

        std::int16_t Signed16(int value) {
            return static_cast<std::int16_t>(std::clamp(value, -32768, 32767));
        }

        float Finite(double value) {
            return std::isfinite(value) ? static_cast<float>(value) : 0.0f;
        }

        std::uint8_t StreamPlayer(int slot) {
            return slot < 0 ? NoStreamPlayer : static_cast<std::uint8_t>(slot);
        }

        // Advances on a fixed grid so coarse poll timers do not stretch the interval.
        bool DueOnGrid(double& next, double now, double interval, double phase) {
            if (next == 0.0) next = now + phase;
            if (now < next) return false;
            next = (std::max)(next + interval, now);
            return true;
        }

        float Countdown(float seconds) {
            constexpr float LongestCountdown = 3600.0f;
            return std::isfinite(seconds) && seconds > 0.0f && seconds <= LongestCountdown ? seconds : 0.0f;
        }

        float MomentAfter(float seconds, float at, float previous) {
            constexpr float SameMoment = 0.5f;
            const float remaining = Countdown(seconds);
            if (remaining <= 0.0f) return 0.0f;
            const float moment = at + remaining;
            return std::abs(moment - previous) <= SameMoment ? previous : moment;
        }

        AbilityRecord AbilityAfter(AbilityRecord record, const Event& e, float at, bool used, bool cancelled) {
            if (record.device != e.device) {
                record.device = e.device;
                record.cooldownStart = 0.0f;
                record.cooldownEnds = 0.0f;
                record.activeEnds = 0.0f;
                record.flags = 0;
            }

            const auto top = static_cast<std::uint8_t>(e.packed >> Layout::kExtraShift);
            if (used && record.uses < 0xffff) ++record.uses;
            if (cancelled && record.cancelled < 0xffff) ++record.cancelled;
            record.mode = static_cast<std::uint8_t>(e.packed >> Layout::kModeShift);

            switch (static_cast<EventCode>((e.packed & Layout::kEventMask) >> Layout::kEventShift)) {
                case EventCode::Start: {
                    record.charges = top;
                    const bool open = !std::isfinite(e.value) || e.value >= OpenEndedRefire;
                    record.flags = static_cast<std::uint8_t>((record.flags | AbilityActive) & ~AbilityOpenEnded);
                    if (open) record.flags |= AbilityOpenEnded;
                    record.activeEnds = open ? at : at + (std::max)(e.value, 0.0f);
                    break;
                }
                case EventCode::Stop:
                case EventCode::Interrupt:
                case EventCode::InterruptAlternate:
                    record.flags = static_cast<std::uint8_t>(record.flags & ~(AbilityActive | AbilityOpenEnded));
                    record.activeEnds = at;
                    break;
                case EventCode::Cooldown:
                    record.cooldownStart = at;
                    record.cooldownEnds = at + top * Layout::kCooldownRangeSeconds / 255.0f;
                    record.flags = static_cast<std::uint8_t>(top == 255 ? record.flags | AbilityCooldownAtLeast : record.flags & ~AbilityCooldownAtLeast);
                    break;
                case EventCode::CooldownComplete:
                    record.cooldownEnds = at;
                    record.flags = static_cast<std::uint8_t>(record.flags & ~AbilityCooldownAtLeast);
                    break;
                default:
                    break;
            }
            return record;
        }

        bool SameAbilityState(const AbilityRecord& a, const AbilityRecord& b) {
            return a.cooldownStart == b.cooldownStart && a.cooldownEnds == b.cooldownEnds && a.activeEnds == b.activeEnds && a.device == b.device && a.uses == b.uses && a.cancelled == b.cancelled && a.charges == b.charges && a.flags == b.flags && a.mode == b.mode;
        }

        template<class Record>
        void PushList(Stream<ListIndexRecord>& index, Stream<Record>& entries, float at, std::span<const Record> list) {
            if (!index.Room() || entries.Room() < list.size()) return;
            const auto offset = static_cast<std::uint32_t>(entries.View().size());
            entries.Append(list);
            index.Push({at, offset, static_cast<std::uint16_t>(list.size()), 0});
        }

        template<class Record>
        bool SameExceptTime(const Record& a, const Record& b) {
            return !std::memcmp(reinterpret_cast<const char*>(&a) + sizeof(float), reinterpret_cast<const char*>(&b) + sizeof(float), sizeof(Record) - sizeof(float));
        }

        template<class Record, class Push>
        void FileInTimeOrder(std::vector<Record>& records, Push&& push) {
            std::stable_sort(records.begin(), records.end(), [](const Record& a, const Record& b) { return a.at < b.at; });
            for (const auto& record : records) {
                push(record);
            }
            records.clear();
        }

        template<class Record>
        void PushMonotonic(Stream<Record>& stream, Record record) {
            const auto written = stream.View();
            record.at = (std::max)(Finite(record.at), written.empty() ? 0.0f : written.back().at);
            stream.Push(record);
        }

    } // namespace

    std::unique_ptr<const Streams> StreamsFromLists(std::span<const TrackPoint> tracks, std::span<const ShotEvent> shots) {
        if (tracks.empty() && shots.empty()) return nullptr;

        struct Counts {
            std::size_t tracks = 0;
            std::size_t shots = 0;
        };

        std::vector<int> order;
        std::map<int, Counts> counts;
        const auto countOf = [&](int player) -> Counts* {
            const auto found = counts.find(player);
            if (found != counts.end()) return &found->second;
            if (order.size() == StreamPlayers) return nullptr;
            order.push_back(player);
            return &counts[player];
        };

        for (const auto& point : tracks) {
            if (auto* count = countOf(point.player)) ++count->tracks;
        }
        for (const auto& shot : shots) {
            if (auto* count = countOf(shot.player)) ++count->shots;
        }

        auto streams = std::make_unique<Streams>();
        streams->Reserve([&](StreamKind kind, std::size_t slot) -> std::size_t {
            if (slot >= order.size()) return 0;
            const auto& count = counts.at(order[slot]);
            return kind == StreamKind::Tracks ? count.tracks : kind == StreamKind::Shots ? count.shots : 0;
        });

        for (const int player : order) {
            streams->SlotOf(player);
        }

        const auto slotOf = [&order](int player) { return static_cast<int>(std::find(order.begin(), order.end(), player) - order.begin()); };
        for (const auto& point : tracks) {
            if (counts.contains(point.player)) streams->PushTrack(slotOf(point.player), {point.at, point.x, point.y, point.z, point.yaw, point.pitch, point.flags});
        }
        for (const auto& shot : shots) {
            if (counts.contains(shot.player)) streams->Of(slotOf(shot.player)).shots.Push({shot.at, shot.x, shot.y, shot.z, shot.device, static_cast<std::uint8_t>(shot.mode), 0, 0, 0});
        }
        return streams;
    }

    void Model::RecordEvent(int id, const Event& e, bool targetKnown) {
        if (!KeepsStreams()) return;

        auto& streams = *streams_;
        const auto player = StreamPlayer(streams.SlotOf(id));
        const auto code = static_cast<std::uint8_t>((e.packed & Layout::kEventMask) >> Layout::kEventShift);
        const float at = static_cast<float>(e.at);

        if (!e.summon) newFlash_.push_back({at, e.packed, e.value, player, static_cast<std::uint8_t>(e.packed & Layout::kSlotMask), code, static_cast<std::uint8_t>((e.packed & Layout::kModeMask) >> Layout::kModeShift)});

        const auto kind = static_cast<EventCode>(code);
        if (kind == EventCode::KillOrAssist) {
            newKills_.push_back({at, player, targetKnown ? StreamPlayer(streams.SlotOf(e.targetPlayer)) : NoStreamPlayer, static_cast<std::uint8_t>((e.packed & Layout::kModeMask) >> Layout::kModeShift), static_cast<std::uint8_t>((e.packed & Layout::kSlotMask) ? 0 : 1), 0, 0});
            return;
        }
        if (kind != EventCode::Hit && kind != EventCode::Healed && kind != EventCode::DamageReceived) return;

        CombatRecord record{at, Finite(e.amount), Finite(e.requested), Finite(e.where.x), Finite(e.where.y), Finite(e.where.z), 0, NoStreamPlayer, NoStreamPlayer, code, 0};
        const auto other = targetKnown ? StreamPlayer(streams.SlotOf(e.targetPlayer)) : NoStreamPlayer;
        constexpr std::uint32_t DamageInfoMask = 0x7f;

        if (kind == EventCode::Hit) {
            record.device = e.device;
            record.source = player;
            record.target = other;
            record.flags = static_cast<std::uint8_t>((e.info & DamageInfoMask) | (e.shield ? CombatShieldHit : 0));
            record.requested = static_cast<float>(e.summon);
        } else if (kind == EventCode::Healed) {
            record.device = e.healerBot;
            record.source = other;
            record.target = player;
        } else {
            record.amount = static_cast<float>(e.packed & 0xffffu);
            record.target = player;
            record.flags = static_cast<std::uint8_t>((e.packed >> Layout::kExtraShift) & DamageInfoMask);
        }

        newCombat_.push_back(record);
    }

    void Model::RecordAbility(int id, int index, const Event& e, bool used, bool cancelled) {
        auto& streams = *streams_;
        const int slot = streams.SlotOf(id);
        if (slot < 0) return;

        auto& newest = recorded_[slot].abilities[index];
        const float at = (std::max)(static_cast<float>(e.at), newest.at);
        auto record = AbilityAfter(newest, e, at, used, cancelled);
        if (SameAbilityState(record, newest)) return;

        record.at = at;
        record.code = static_cast<std::uint8_t>((e.packed & Layout::kEventMask) >> Layout::kEventShift);
        newest = record;
        streams.Of(slot).abilities[index].Push(record);
    }

    bool Model::PawnReadDue(int id) {
        const int slot = streams_->SlotOf(id);
        return KeepsStreams() && slot >= 0 && DueOnGrid(recorded_[slot].nextPawnRead, data_.seconds, TrackInterval, (slot % 2) * TrackInterval / 2.0);
    }

    bool Model::InfoReadDue(int id) {
        const int slot = streams_->SlotOf(id);
        return KeepsStreams() && slot >= 0 && DueOnGrid(recorded_[slot].nextInfoRead, data_.seconds, InfoReadInterval, slot * InfoReadInterval / StreamPlayers);
    }

    bool Model::EffectsReadDue(int id) {
        const int slot = streams_->SlotOf(id);
        return KeepsStats() && slot >= 0 && DueOnGrid(recorded_[slot].nextEffectsRead, data_.seconds, EffectsReadInterval, slot * EffectsReadInterval / 10.0);
    }

    bool Model::StatusReadDue(int id) {
        const int slot = streams_->SlotOf(id);
        return KeepsStreams() && slot >= 0 && DueOnGrid(recorded_[slot].nextStatusRead, data_.seconds, StatusReadInterval, slot * StatusReadInterval / 10.0);
    }

    bool Model::SlowInfoReadDue(int id) {
        const int slot = streams_->SlotOf(id);
        return KeepsStats() && slot >= 0 && DueOnGrid(recorded_[slot].nextSlowRead, data_.seconds, SlowInfoInterval, slot * SlowInfoInterval / 10.0);
    }

    bool Model::ObjectiveReadDue() {
        return KeepsStreams() && DueOnGrid(nextObjectiveRead_, data_.seconds, ObjectiveReadInterval, 0.0);
    }

    bool Model::DeployablesReadDue() {
        return KeepsStats() && DueOnGrid(nextDeployablesRead_, data_.seconds, DeployablesReadInterval, 0.125);
    }

    std::uint8_t Model::StreamSlot(int id) {
        return StreamPlayer(streams_->SlotOf(id));
    }

    void Model::AskAhead() const {
        using ReadAhead::AskBetween;
        for (const auto& state : std::span(playerStates_.data(), playerStateCount_))
            AskBetween(&state, &state.cursor.cycles);
        for (const auto& recorded : recorded_)
            AskBetween(&recorded, &recorded.abilities);
        for (const auto& state : std::span(playerStates_.data(), playerStateCount_)) {
            if (!state.player) continue;
            // A map's node holds its links and the key before the player.
            constexpr std::size_t Links = 48;
            AskBetween(reinterpret_cast<const char*>(state.player) - Links, &state.player->abilityUses);
            AskBetween(&state.player->lives, state.player + 1);
        }
    }

    void Model::SetEffects(int id, const EffectList& list) {
        auto& streams = *streams_;
        const int slot = streams.SlotOf(id);
        if (slot < 0) return;

        auto& recorded = recorded_[slot];
        if (!std::memcmp(&list, &recorded.effects, sizeof(list))) return;

        const float now = static_cast<float>(data_.seconds);
        std::array<EffectRecord, EffectSlots> entries{};
        std::size_t count = 0;
        for (std::size_t i = 0; i < EffectSlots; ++i) {
            const auto& entry = list[i];
            const auto& before = recorded.effects[i];
            const float length = Countdown(entry.timeRemaining);
            // Extra counts up when a status starts over with the time it had.
            const bool same = entry.group == before.group && !std::memcmp(&entry.timeRemaining, &before.timeRemaining, sizeof(float)) && entry.stacks == before.stacks && entry.extra == before.extra;
            recorded.effectEnds[i] = same ? recorded.effectEnds[i] : (length > 0.0f ? now + length : 0.0f);
            if (entry.group) entries[count++] = {entry.group, recorded.effectEnds[i], length, entry.extra, static_cast<std::uint8_t>(i), entry.stacks, 0};
        }

        recorded.effects = list;
        auto& player = streams.Of(slot);
        PushList<EffectRecord>(player.effectIndex, player.effects, now, std::span<const EffectRecord>(entries.data(), count));
    }

    void Model::SetStatus(int id, StatusReading reading) {
        auto& streams = *streams_;
        const int slot = streams.SlotOf(id);
        if (slot < 0) return;

        auto& recorded = recorded_[slot];
        const float now = static_cast<float>(data_.seconds);

        auto& meters = reading.meters;
        meters.at = now;
        for (float* field : {&meters.zoom, &meters.accuracy, &meters.combatTime, &meters.meter, &meters.meter2}) {
            *field = Finite(*field);
        }
        if (!SameExceptTime(meters, recorded.meters)) {
            recorded.meters = meters;
            streams.Of(slot).meters.Push(meters);
        }

        reading.marks.at = now;
        if (!SameExceptTime(reading.marks, recorded.marks)) {
            recorded.marks = reading.marks;
            streams.Of(slot).marks.Push(reading.marks);
        }

        reading.sight.at = now;
        reading.sight.softRevealFeet = Finite(reading.sight.softRevealFeet);
        if (!SameExceptTime(reading.sight, recorded.sight)) {
            recorded.sight = reading.sight;
            streams.Of(slot).sight.Push(reading.sight);
        }
    }

    void Model::SetSlowInfo(int id, const SlowInfoReading& r) {
        auto& streams = *streams_;
        const int slot = streams.SlotOf(id);
        if (slot < 0) return;

        auto& recorded = recorded_[slot];
        const float now = static_cast<float>(data_.seconds);
        const auto player = StreamPlayer(slot);

        auto loadout = r.loadout;
        loadout.at = now;
        if (!SameExceptTime(loadout, recorded.loadout)) {
            recorded.loadout = loadout;
            streams.Of(slot).loadout.Push(loadout);
            // A recorded match's save takes the items from the recording.
            const auto owner = data_.players.find(id);
            if (!KeepsStreams() && owner != data_.players.end() && !ReadsEmpty(loadout)) owner->second.shop = ShopSlots::Of(loadout);
        }

        auto& scores = recorded.scoresRead;
        scores.credits = r.credits;
        scores.earned = r.earned;
        scores.spent = r.spent;
        scores.xp = r.xp;
        scores.level = r.level;
        scores.playerScore = r.playerScore;
        scores.ping = r.ping;

        for (std::size_t i = 0; i < PingSlots; ++i) {
            const auto& ping = r.pings[i];
            const float started = Finite(ping.startedAt);
            if (started == recorded.pingStarts[i]) continue;
            recorded.pingStarts[i] = started;
            if (ping.pinging) AddNote(NoteKind::Ping, player, ping.type, Finite(ping.x), Finite(ping.y), Finite(ping.z));
        }

        const std::array<float, 3> waypoint = {Finite(r.waypoint[0]), Finite(r.waypoint[1]), Finite(r.waypoint[2])};
        if (waypoint != recorded.waypoint) {
            recorded.waypoint = waypoint;
            AddNote(NoteKind::Waypoint, player, 0, waypoint[0], waypoint[1], waypoint[2]);
        }

        if (r.instruction != recorded.instruction) {
            recorded.instruction = r.instruction;
            AddNote(NoteKind::Instruction, player, r.instruction);
        }
    }

    void Model::AddNote(NoteKind kind, std::uint8_t player, int text, float x, float y, float z) {
        streams_->Notes().Push({static_cast<float>(data_.seconds), x, y, z, text, player, static_cast<std::uint8_t>(kind), {}});
    }

    void Model::SetObjective(ObjectiveReading r) {
        auto& record = r.record;
        const float now = static_cast<float>(data_.seconds);
        record.at = now;
        gatesOpenedOnce_ = gatesOpenedOnce_ || (record.flags & (ObjectiveGatesOpenedOnce | ObjectiveGatesOpen | ObjectiveAttackerGatesOpen | ObjectiveDefenderGatesOpen));
        if (gatesOpenedOnce_) record.flags |= ObjectiveGatesOpenedOnce;

        const bool pointOvertime = r.pointOvertimeSteps != pointOvertimeSteps_;
        const bool payloadOvertime = r.payloadOvertimeSteps != payloadOvertimeSteps_;
        pointOvertimeSteps_ = r.pointOvertimeSteps;
        payloadOvertimeSteps_ = r.payloadOvertimeSteps;
        record.overtimeEndsAt = objective_.overtimeEndsAt;
        if (pointOvertime) record.overtimeEndsAt = now + Countdown(record.pointOvertime);
        if (payloadOvertime) record.overtimeEndsAt = now + Countdown(record.payloadOvertime);

        for (float* field : {&record.clockEndsAt,       &record.clockLeft,         &record.clockLength,       &record.secondEndsAt,     &record.secondLeft,   &record.secondLength, &record.pointOvertime,    &record.payloadOvertime,         &record.overtimeEndsAt,   &record.roundElapsed,
                             &record.roundLength,       &record.payload,           &record.checkpoint1,       &record.checkpoint2,      &record.pushDistance, &record.potgAt,       &record.teams[0].tickets, &record.teams[0].secondaryScore, &record.teams[1].tickets, &record.teams[1].secondaryScore,
                             &record.points[0].percent, &record.points[1].percent, &record.points[2].percent, &record.points[3].percent}) {
            *field = Finite(*field);
        }

        if (!SameExceptTime(record, objective_)) {
            objective_ = record;
            streams_->Objective().Push(record);
        }
        if (r.persistentText != persistentText_) {
            persistentText_ = r.persistentText;
            AddNote(NoteKind::PersistentText, NoStreamPlayer, r.persistentText);
        }
        if (r.alertIncrement != alertIncrement_ || r.alertText != alertText_) {
            alertIncrement_ = r.alertIncrement;
            alertText_ = r.alertText;
            AddNote(NoteKind::Alert, NoStreamPlayer, r.alertText);
        }
    }

    void Model::SetDeployables(std::span<const DeployableRecord> frame) {
        const auto count = (std::min)(frame.size(), MaximumDeployablesInFrame);
        const float now = static_cast<float>(data_.seconds);
        std::array<DeployableRecord, MaximumDeployablesInFrame> clean{};
        for (std::size_t i = 0; i < count; ++i) {
            auto record = frame[i];
            for (float* field : {&record.x, &record.y, &record.z, &record.endsAt, &record.lifespan}) {
                *field = Finite(*field);
            }
            clean[i] = record;
        }
        if (count == deployableCount_ && (!count || !std::memcmp(clean.data(), deployables_.data(), count * sizeof(DeployableRecord)))) return;

        deployableCount_ = count;
        if (count) std::memcpy(deployables_.data(), clean.data(), count * sizeof(DeployableRecord));
        auto& streams = *streams_;
        PushList<DeployableRecord>(streams.DeployableIndex(), streams.Deployables(), now, std::span<const DeployableRecord>(clean.data(), count));
    }

    void Model::SetPieces(std::span<const PieceRecord> frame) {
        const auto count = (std::min)(frame.size(), MaximumPiecesInFrame);
        const float now = static_cast<float>(data_.seconds);
        std::array<PieceRecord, MaximumPiecesInFrame> clean{};
        for (std::size_t i = 0; i < count; ++i) {
            auto record = frame[i];
            record.at = now;
            for (float* field : {&record.x, &record.y, &record.z, &record.bornAt, &record.mesh.x, &record.mesh.y, &record.mesh.z, &record.mesh.scale}) {
                *field = Finite(*field);
            }
            clean[i] = record;
        }
        if (count == pieceCount_ && std::equal(clean.begin(), clean.begin() + static_cast<std::ptrdiff_t>(count), pieces_.begin(), SameExceptTime<PieceRecord>)) return;

        const bool hadAny = pieceCount_ > 0;
        pieceCount_ = count;
        if (count) std::memcpy(pieces_.data(), clean.data(), count * sizeof(PieceRecord));

        auto& stream = streams_->Pieces();
        if (!count) {
            if (hadAny) stream.Push(PieceRecord{now});
            return;
        }
        if (stream.Room() >= count) stream.Append(std::span<const PieceRecord>(clean.data(), count));
    }

    void Model::AddProjectile(ProjectileRecord record) {
        record.at = static_cast<float>(data_.seconds);
        for (float* field : {&record.x, &record.y, &record.z, &record.vx, &record.vy, &record.vz, &record.dx, &record.dy, &record.dz, &record.generic1, &record.generic2, &record.dilation}) {
            *field = Finite(*field);
        }

        streams_->Projectiles().Push(record);
    }

    void Model::AddBombBag(BombBagRecord record) {
        record.at = static_cast<float>(data_.seconds);
        for (float& value : record.focus) {
            value = Finite(value);
        }

        record.speed = Finite(record.speed);
        record.fuse = Finite(record.fuse);
        for (auto& point : record.points) {
            for (float& value : point) {
                value = Finite(value);
            }
        }

        streams_->BombBags().Push(record);
    }

    void Model::AddFireSpot(FireSpotRecord record) {
        for (float* field : {&record.at, &record.x, &record.y, &record.z, &record.radius}) {
            *field = Finite(*field);
        }
        PushMonotonic(streams_->FireSpots(), record);
    }

    void Model::AddSound(SoundRecord record, std::uint8_t sideFlags, std::uint32_t thirdPerson) {
        auto& sounds = streams_->Sounds();
        const auto written = sounds.View();
        const float earliest = written.empty() ? 0.0f : written.back().at;
        record.at = std::isfinite(record.at) ? (std::max)(record.at, earliest) : earliest;
        for (float* field : {&record.x, &record.y, &record.z}) {
            *field = Finite(*field);
        }

        const auto index = static_cast<std::uint32_t>(written.size());
        if (sounds.Push(record) && sideFlags) streams_->SoundSides().Push({record.at, index, thirdPerson, sideFlags, {}});
    }

    void Model::SetPawnReading(int id, const PawnReading& r) {
        auto& streams = *streams_;
        const int slot = streams.SlotOf(id);
        if (slot < 0) return;

        auto& recorded = recorded_[slot];
        const VitalsRecord vitals{static_cast<float>(data_.seconds), Unsigned16(r.health), Unsigned16(r.maxHealth), Unsigned16(r.shield), Unsigned16(r.maxShield), Unsigned16(r.armor), recorded.maxArmor};
        const auto& seen = recorded.vitals;
        if (!recorded.hasVitals || vitals.health != seen.health || vitals.maxHealth != seen.maxHealth || vitals.shield != seen.shield || vitals.maxShield != seen.maxShield || vitals.armor != seen.armor || vitals.maxArmor != seen.maxArmor) {
            recorded.vitals = vitals;
            recorded.hasVitals = true;
            streams.Of(slot).vitals.Push(vitals);
        }

        const bool anyEmote = std::any_of(r.emotes.begin(), r.emotes.end(), [](std::int32_t item) { return item != 0; });
        if (anyEmote && r.emotes != recorded.emotes) {
            recorded.emotes = r.emotes;
            EmotesRecord emotes{static_cast<float>(data_.seconds), {}};
            std::copy(r.emotes.begin(), r.emotes.end(), emotes.items);
            streams.Of(slot).emotes.Push(emotes);
        }

        const ManaRecord mana{static_cast<float>(data_.seconds), Finite(r.mana), Finite(r.maxMana)};
        if (!recorded.mana || !SameExceptTime(mana, *recorded.mana)) {
            recorded.mana = mana;
            streams.Of(slot).mana.Push(mana);
        }

        auto state = recorded.state;
        state.maxAmmo = Signed16(r.maxAmmo);
        state.stealth = r.stealth;
        state.stun = r.stun;
        state.mount = r.mount;
        state.flags = (state.flags & StateInfoFlags) | (r.flags & StatePawnFlags);
        state.conditions = r.conditions;
        if (!std::memcmp(&state, &recorded.state, sizeof(state))) return;

        recorded.state = state;
        changedStates_ |= 1u << slot;
    }

    void Model::SetInfoReading(int id, const InfoReading& r) {
        const int slot = streams_->SlotOf(id);
        if (slot < 0) return;

        auto& recorded = recorded_[slot];
        recorded.maxArmor = Unsigned16(r.maxArmor);
        auto state = recorded.state;
        state.ammo = Signed16(r.ammo);
        state.ult = Unsigned16(r.ult);
        state.ultRequired = Unsigned16(r.ultRequired);
        state.streak = static_cast<std::uint8_t>(std::clamp(r.streak, 0, 255));

        const float now = static_cast<float>(data_.seconds);
        state.respawnAt = MomentAfter(r.respawnIn, now, state.respawnAt);
        state.ultReadyAt = MomentAfter(r.ultReadyIn, now, state.ultReadyAt);
        state.flags = (state.flags & StatePawnFlags) | (r.flags & StateInfoFlags);
        if (!std::memcmp(&state, &recorded.state, sizeof(state))) return;

        recorded.state = state;
        changedStates_ |= 1u << slot;
    }

    void Model::FileKills() {
        if (newKills_.empty()) return;
        std::stable_sort(newKills_.begin(), newKills_.end(), [](const KillRecord& a, const KillRecord& b) { return a.at < b.at; });

        auto& stream = streams_->Kills();
        const auto step = [](std::uint16_t& count) { return count < 0xffff ? ++count : count; };
        for (auto& kill : newKills_) {
            if (kill.killer < StreamPlayers) kill.total = step(kill.assist ? recorded_[kill.killer].assists : recorded_[kill.killer].kills);
            if (kill.victim < StreamPlayers) kill.deaths = kill.assist ? recorded_[kill.victim].deaths : step(recorded_[kill.victim].deaths);
            stream.Push(kill);
        }

        newKills_.clear();
    }

    void Model::FileScores() {
        auto& streams = *streams_;
        const auto now = data_.seconds;
        for (const auto& [id, player] : data_.players) {
            const int slot = streams.SlotOf(id);
            if (slot < 0) continue;

            auto& recorded = recorded_[slot];
            const std::array<int, 3> counted = {player.scores.kills, player.scores.deaths, player.scores.assists};
            if (counted == recorded.scoredKillsDeathsAssists && now < recorded.nextScores) continue;

            recorded.scoredKillsDeathsAssists = counted;
            recorded.nextScores = now + ScoresInterval;
            auto next = recorded.scoresRead;
            static_assert(sizeof(next.values) == sizeof(player.rawScores));
            std::memcpy(next.values, player.rawScores.data(), sizeof(next.values));
            next.at = static_cast<float>(now);
            if (recorded.hasScores && SameExceptTime(next, recorded.scores)) continue;

            recorded.hasScores = true;
            recorded.scores = next;
            streams.Of(slot).scores.Push(next);
        }
    }

    void Model::FileRecords() {
        if (!KeepsStreams()) return;

        auto& streams = *streams_;
        FileInTimeOrder(newFlash_, [&streams](const FlashRecord& record) { streams.PushFlash(record); });
        FileInTimeOrder(newCombat_, [&streams](const CombatRecord& record) { streams.Combat().Push(record); });
        FileKills();
        FileScores();

        const float now = static_cast<float>(data_.seconds);
        for (std::size_t slot = 0; changedStates_ && slot < StreamPlayers; ++slot) {
            const auto bit = 1u << slot;
            if (!(changedStates_ & bit)) continue;
            changedStates_ &= ~bit;
            recorded_[slot].state.at = now;
            streams.Of(static_cast<int>(slot)).state.Push(recorded_[slot].state);
        }

        // Close active abilities on respawn in case death stopped them without flashing an end event.
        for (std::size_t slot = 0; respawnedSlots_ && slot < StreamPlayers; ++slot) {
            const auto bit = 1u << slot;
            if (!(respawnedSlots_ & bit)) continue;
            respawnedSlots_ &= ~bit;
            auto& abilities = recorded_[slot].abilities;
            for (std::size_t index = 0; index < abilities.size(); ++index) {
                auto& newest = abilities[index];
                if (!(newest.flags & AbilityActive)) continue;
                newest.flags = static_cast<std::uint8_t>(newest.flags & ~(AbilityActive | AbilityOpenEnded));
                newest.at = (std::max)(now, newest.at);
                newest.activeEnds = newest.at;
                newest.code = 0;
                streams.Of(static_cast<int>(slot)).abilities[index].Push(newest);
            }
        }
    }

    void Model::SampleTracks() {
        if (!DueOnGrid(nextTrackSample_, data_.seconds, TrackInterval, 0.0)) return;

        auto& streams = *streams_;
        for (std::size_t i = 0; i < playerStateCount_; ++i) {
            auto& entry = playerStates_[i];
            auto& cursor = entry.cursor;
            const auto actions = std::exchange(cursor.actionsSinceTrack, std::uint8_t{0});
            const auto& sample = cursor.previous;
            if (!cursor.known || !sample.alive || !ValidPosition(sample.position)) continue;
            if (cursor.streamSlot < 0) cursor.streamSlot = streams.SlotOf(entry.id);
            if (cursor.streamSlot >= 0) {
                streams.PushTrack(cursor.streamSlot, {static_cast<float>(data_.seconds), static_cast<float>(sample.position.x), static_cast<float>(sample.position.y), static_cast<float>(sample.position.z), SignedRotationDegrees(sample.yaw), SignedRotationDegrees(sample.pitch), actions | (sample.falling ? TrackFalling : 0u) | sample.state});
            }
        }
    }

    void Model::AddShot(int player, double at, const Position& end, int device, int mode, unsigned slot, bool clientEnd) {
        if (!ValidPosition(end) || (end.x == 0.0 && end.y == 0.0 && end.z == 0.0)) return;
        if (slot != 1) {
            const auto* state = FindTrackState(player);
            if (state && state->cursor.respawnedThisPoll) return;
        }

        newShots_.push_back({{static_cast<float>(at), player, static_cast<float>(end.x), static_cast<float>(end.y), static_cast<float>(end.z), device, mode}, static_cast<std::uint8_t>(slot), static_cast<std::uint8_t>(clientEnd ? ShotClientEnd : 0)});
    }

    void Model::AddRecoil(int player, RecoilRecord kick) {
        if (!data_.active) return;
        const int slot = streams_->SlotOf(player);
        if (slot >= 0) PushMonotonic(streams_->Of(slot).recoils, kick);
    }

    void Model::AddPellets(int player, PelletRecord volley) {
        if (!data_.active) return;
        const int slot = streams_->SlotOf(player);
        if (slot >= 0) PushMonotonic(streams_->Of(slot).pellets, volley);
    }

    void Model::AddAim(int player, AimRecord aim) {
        if (!data_.active) return;
        const int slot = streams_->SlotOf(player);
        if (slot < 0) return;

        auto& last = recorded_[slot].aim;
        aim.at = (std::max)(Finite(aim.at), last ? last->at : 0.0f);
        if (last && last->yaw == aim.yaw && last->pitch == aim.pitch && last->at >= aim.at) return;
        last = aim;
        streams_->Of(slot).aims.Push(aim);
    }

    void Model::AddOwnCamera(OwnCameraRecord view) {
        // Finer times than this only make the file longer.
        constexpr float StepsPerSecond = 1024;
        view.at = std::round(view.at * StepsPerSecond) / StepsPerSecond;
        if (data_.active) PushMonotonic(streams_->OwnCamera(), view);
    }

    void Model::AddOwnAction(OwnActionRecord action) {
        if (data_.active) PushMonotonic(streams_->OwnActions(), action);
    }

    void Model::SetIdleMove(int player, bool firstPerson, std::uint8_t move) {
        const int slot = data_.active ? streams_->SlotOf(player) : -1;
        if (slot < 0) return;
        auto& last = recorded_[slot].idleMoves[firstPerson];
        if (last == move) return;
        last = move;
        PushMonotonic(streams_->Of(slot).idleMoves, IdleMoveRecord{static_cast<float>(data_.seconds), move, firstPerson});
    }

    void Model::SetCharges(int player, ChargesRecord charges) {
        const int slot = data_.active ? streams_->SlotOf(player) : -1;
        if (slot < 0) return;
        auto& last = recorded_[slot].charges;
        if (last && SameExceptTime(charges, *last)) return;
        charges.at = static_cast<float>(data_.seconds);
        last = charges;
        PushMonotonic(streams_->Of(slot).charges, charges);
    }

    void Model::FileNewShots() {
        if (newShots_.empty()) return;
        std::stable_sort(newShots_.begin(), newShots_.end(), [](const PendingShot& a, const PendingShot& b) { return a.shot.at != b.shot.at ? a.shot.at < b.shot.at : a.shot.player < b.shot.player; });

        auto& streams = *streams_;
        for (const auto& [shot, equip, flags] : newShots_) {
            const int slot = streams.SlotOf(shot.player);
            if (slot >= 0) streams.Of(slot).shots.Push({shot.at, shot.x, shot.y, shot.z, shot.device, static_cast<std::uint8_t>(shot.mode), equip, static_cast<std::uint8_t>(ShotRepeatsLeftOut | flags), 0});
        }

        newShots_.clear();
    }

} // namespace MatchLedger
