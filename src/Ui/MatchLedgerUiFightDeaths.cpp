#include "Ui/MatchLedgerUiFightDeaths.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <limits>
#include <optional>

#include "FightView/MatchLedgerShotFlight.h"

namespace MatchLedger::Ui::Detail {

    namespace {
        // Longer than anyone stays on a pawn they possess.
        constexpr double LastSeconds = 30;

        // A pawn that was killed and doesn't say it is dead. By ATgPawn_Lazarus he is killed for good after 4 s, or whole again
        // 2.5 s after his ultimate has him rise (FinishResurrection).
        std::optional<FeignedDeath> FeignedBy(const PlayerStreams& own, const KillEvent& kill) {
            constexpr unsigned UltimateSlot = 2;
            constexpr float SaidDeadBy = 0.3f;
            constexpr float KilledForGoodAfter = 4;
            constexpr float RecordedLate = 1;
            constexpr float PutsTogetherFor = 2.5f;
            const auto killedAt = static_cast<float>(kill.at);
            const auto* state = LastAt(own.state.View(), killedAt + SaidDeadBy);
            if (!state || state->flags & StateDead) return std::nullopt;
            const auto uses = Window(own.abilities[static_cast<std::size_t>(AbilityIndex(UltimateSlot))].View(), killedAt, killedAt + KilledForGoodAfter + RecordedLate);
            const auto rise = std::ranges::find(uses, static_cast<std::uint8_t>(EventCode::Fire), &AbilityRecord::code);
            if (rise == uses.end()) return FeignedDeath{kill.at, kill.at + KilledForGoodAfter};
            return FeignedDeath{kill.at, rise->at + PutsTogetherFor, rise->at};
        }

        // When a killed player is there again: as they rise, or at the first point of their next life.
        double BackAt(const Player& player, const PlayerStreams& own, const KillEvent& kill) {
            constexpr double PointsMayOutlastTheKill = 0.25;
            if (const auto feigned = FeignedBy(own, kill); feigned && feigned->risesAt) return *feigned->risesAt;
            const auto points = own.tracks.View();
            const auto life = std::ranges::upper_bound(player.lives, kill.at, {}, &Life::start);
            const double from = life == player.lives.end() ? kill.at + PointsMayOutlastTheKill : life->start;
            const auto back = std::ranges::lower_bound(points, static_cast<float>(from), {}, &TrackRecord::at);
            return back == points.end() ? DBL_MAX : back->at;
        }

        // How far down the floor is that a killed player comes down on, infinite without one, and 0 for who stays where they are.
        double DropUnder(const Position& from, bool offFeet, const ChampionAssets::Model* model) {
            constexpr double TypicalRadius = 35;
            constexpr double TypicalHalfHeight = 68;
            constexpr double Deepest = 5000;
            // A floor this close holds who is off their feet (TgPawn.PlayDeathAnimation). Who isn't stands as far over the
            // floor of the map's look on some steps, and further only after a jump since their last point.
            constexpr double Held = 8;
            constexpr double HeldOnFoot = 24;
            const auto world = ShotFlight::WorldCollision();
            if (!world) return 0;
            const double radius = model && model->radius > 0 ? model->radius : TypicalRadius;
            const double halfHeight = model && model->halfHeight > 0 ? model->halfHeight : TypicalHalfHeight;
            const Position deep{from.x, from.y, from.z - Deepest};
            const auto under = world->Trace(from, deep);
            if (under && under->fraction * Deepest - halfHeight <= (offFeet ? Held : HeldOnFoot)) return 0;
            const double share = world->SweepBox(from, deep, radius);
            return share < 1 ? (std::max)(0.0, share * Deepest + radius - halfHeight) : std::numeric_limits<double>::infinity();
        }

        bool FrozenAt(const Snapshot& s, int slot, double moment, bool mayLoad) {
            constexpr int Freeze = 15017; // The behaviour UTgEffectGroup::HandleStatusEffects counts in s_FreezeBehaviorCount.
            const PlayerStreams& own = s.streams->Of(slot);
            const auto on = ListAt(own.effectIndex.View(), own.effects.View(), static_cast<float>(moment));
            return std::ranges::any_of(on, [mayLoad](const auto& entry) {
                if (mayLoad) ChampionAssets::RequestStatusLooks({&entry.group, 1});
                return ChampionAssets::KindOfStatus(entry.group).behavior == Freeze;
            });
        }

        // Why the pawn said it died, in a recording that keeps it.
        std::optional<DeathReason> ReasonOf(std::span<const PlayerStateRecord> states, double killedAt) {
            constexpr double Around = 0.5;
            std::optional<DeathReason> reason;
            for (const auto& state : Window(states, static_cast<float>(killedAt - Around), static_cast<float>(killedAt + Around)))
                if (state.conditions & ConditionsKept && state.flags & StateDead) reason = static_cast<DeathReason>(state.conditions >> ConditionDeathShift & ConditionDeathMask);
            return reason;
        }

        // Which of the game's deaths it was. Older recordings keep no reason: the hit that killed them and what was on them
        // say it, in the order the game goes by (TgPawn.UpdateDeathReason, TgPawn.Died).
        void TakeDeath(const Snapshot& s, const Player& victim, int slot, const KillEvent& kill, bool mayLoad, FightPose::Fall& fall) {
            constexpr double HitBefore = 1;
            constexpr double HitAfter = 0.15;
            constexpr double ListsLead = 0.05; // The list may already lack what the kill took off them.
            const Player* killer = PlayerById(s, kill.killer);
            if (!killer || kill.killer == kill.victim) return;
            const int killerSlot = SlotOfPlayer(s, kill.killer);
            const auto hits = Window(s.streams->Combat().View(), static_cast<float>(kill.at - HitBefore), static_cast<float>(kill.at + HitAfter));
            const auto hit = std::find_if(hits.rbegin(), hits.rend(), [&](const CombatRecord& record) { return HitCode(record) && record.target == slot && record.source == killerSlot; });
            const int device = hit == hits.rend() ? 0 : hit->device;
            const auto look = LookOf(*killer);
            if (mayLoad) {
                ChampionAssets::RequestAbilityEffects(look);
                ChampionAssets::RequestDeviceViews({&device, 1});
            }
            const auto view = ChampionAssets::ReadDeviceView(device);
            // A skin's damage type takes the place of any its wearer deals, but not of a summon's.
            const auto effects = hit == hits.rend() || !SummonOf(*hit) ? ChampionAssets::ReadAbilityEffects(look) : nullptr;
            const auto own = ChampionAssets::ReadAbilityEffects(LookOf(victim));
            const bool skinned = effects && effects->kill.hiddenAfter > 0;
            const bool covered = skinned && !(own && own->diesPlainly);

            const auto reason = ReasonOf(s.streams->Of(slot).state.View(), kill.at);
            if (reason ? *reason == DeathReason::Eaten || *reason == DeathReason::Devoured : view->eats) {
                fall.death = FightPose::Death::Eaten;
                fall.hiddenAt = fall.killedAt;
            } else if (reason ? *reason == DeathReason::Executed : view->executes && !skinned) {
                fall.death = FightPose::Death::Executed;
            } else if (reason ? *reason == DeathReason::Frozen : FrozenAt(s, slot, kill.at - ListsLead, mayLoad)) {
                fall.death = FightPose::Death::Shattered;
                fall.hiddenAt = fall.killedAt;
            } else if (covered) {
                fall.death = FightPose::Death::Covered;
                fall.killer = kill.killer;
                fall.hiddenAt = fall.LandsAt() + effects->kill.hiddenAfter;
            }
        }

        std::optional<FightPose::Track> BodyOf(const Snapshot& s, const Player& player, int slot, const KillEvent& kill, bool mayLoad) {
            constexpr std::uint32_t OffFeet = TrackFalling | TrackPhysicsMask << TrackPhysicsShift;
            auto track = TrackBetween(s, slot, kill.at - LastSeconds, kill.at);
            const auto stood = BodyAt(track, static_cast<float>(kill.at));
            if (!stood) return std::nullopt;
            const auto model = ChampionAssets::Read(LookOf(player)).model;
            const TrackRecord& last = track.points.back();
            // Killed on a pawn they possess, it is their own body that falls, where it stood.
            const auto possession = model && model->possessedBot ? FightPose::PossessionAt(track.points, last.at) : std::nullopt;
            if (const TrackRecord* own = possession ? possession->body : nullptr) {
                track.points = track.points.first(possession->first);
                track.travelled = track.travelled.first(possession->first);
                track.ownSteps = {};
                track.aims = {};
                track.fall = {kill.at, {own->x, own->y, own->z}};
                return track;
            }

            track.fall = {kill.at, stood->at, DropUnder(stood->at, (last.flags & OffFeet) != 0, model.get())};
            TakeDeath(s, player, slot, kill, mayLoad, *track.fall);
            return track;
        }

        std::optional<FightPose::Track> BodyOffMap(const Snapshot& s, const Player& player, int slot, double end) {
            // Some maps have scenery below their edges, so the floor doesn't tell. Slower ones are a round's reset during a jump.
            constexpr double SlowestFall = -400;
            auto track = TrackBetween(s, slot, end - LastSeconds, end);
            track.fall = FallOffMap(track, player, end);
            if (!track.fall || track.fall->speed.z > SlowestFall) return std::nullopt;
            return track;
        }
    } // namespace

    std::map<int, FightPose::Track> DeadBodies(const Snapshot& s, const Fight& fight, double moment, int watching, double othersEarlier, bool mayLoad) {
        // Twice the longest anyone has waited for their next life.
        constexpr double LongestWait = 60;
        std::map<int, FightPose::Track> bodies;
        if (!s.streams) return bodies;
        for (auto kill = std::ranges::lower_bound(s.killLog, moment - LongestWait, {}, &KillEvent::at); kill != s.killLog.end() && kill->at <= moment; ++kill) {
            const double shownAt = kill->victim == watching ? moment : moment - othersEarlier;
            const Player* player = PlayerById(s, kill->victim);
            const int slot = SlotOfPlayer(s, kill->victim);
            if (!player || slot < 0 || kill->at > shownAt || HiddenWhileFightRuns(s, fight, *player)) continue;
            if (BackAt(*player, s.streams->Of(slot), *kill) <= shownAt) continue;
            if (auto body = BodyOf(s, *player, slot, *kill, mayLoad)) bodies.insert_or_assign(player->id, std::move(*body));
        }
        for (const auto& [id, player] : s.players) {
            const double shownAt = id == watching ? moment : moment - othersEarlier;
            const auto life = std::find_if(player.lives.rbegin(), player.lives.rend(), [shownAt](const Life& each) { return each.end <= shownAt; });
            const int slot = SlotOfPlayer(s, id);
            if (life == player.lives.rend() || life == player.lives.rbegin() || life->killer || life.base()->start <= shownAt || slot < 0 || HiddenWhileFightRuns(s, fight, player)) continue;
            if (auto body = BodyOffMap(s, player, slot, life->end)) bodies.insert_or_assign(id, std::move(*body));
        }
        return bodies;
    }

    FightPose::Doings DoingsOfDead(const Snapshot& s, const FightPose::Track& body) {
        auto doings = DoingsOf(s, body.player);
        doings.killedAt = static_cast<float>(body.fall->killedAt + ActionsLead(s, body.player));
        return doings;
    }

    std::optional<FeignedDeath> LastFeignedDeath(const Snapshot& s, int player, double moment) {
        constexpr double Within = 10;
        std::optional<FeignedDeath> last;
        const PlayerStreams* own = s.streams ? s.StreamsOf(player) : nullptr;
        for (auto kill = std::ranges::lower_bound(s.killLog, moment - Within, {}, &KillEvent::at); own && kill != s.killLog.end() && kill->at <= moment; ++kill)
            if (kill->victim == player) last = FeignedBy(*own, *kill);
        return last;
    }

} // namespace MatchLedger::Ui::Detail
