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

        // When a killed player is there again: at the first point of their next life.
        double BackAt(const Player& player, std::span<const TrackRecord> points, const KillEvent& kill) {
            constexpr double PointsMayOutlastTheKill = 0.25;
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

        std::optional<FightPose::Track> BodyOf(const Snapshot& s, const Player& player, int slot, const KillEvent& kill) {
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
            return track;
        }

        std::optional<FightPose::Track> BodyOffMap(const Snapshot& s, const Player& player, int slot, double end) {
            auto track = TrackBetween(s, slot, end - LastSeconds, end);
            track.fall = FallOffMap(track, player, end);
            if (!track.fall || !std::isinf(DropUnder(track.fall->from, true, ChampionAssets::Read(LookOf(player)).model.get()))) return std::nullopt;
            return track;
        }
    } // namespace

    std::map<int, FightPose::Track> DeadBodies(const Snapshot& s, const Fight& fight, double moment, int watching, double othersEarlier) {
        // Twice the longest anyone has waited for their next life.
        constexpr double LongestWait = 60;
        std::map<int, FightPose::Track> bodies;
        if (!s.streams) return bodies;
        for (auto kill = std::ranges::lower_bound(s.killLog, moment - LongestWait, {}, &KillEvent::at); kill != s.killLog.end() && kill->at <= moment; ++kill) {
            const double shownAt = kill->victim == watching ? moment : moment - othersEarlier;
            const Player* player = PlayerById(s, kill->victim);
            const int slot = SlotOfPlayer(s, kill->victim);
            if (!player || slot < 0 || kill->at > shownAt || HiddenWhileFightRuns(s, fight, *player)) continue;
            if (BackAt(*player, s.streams->Of(slot).tracks.View(), *kill) <= shownAt) continue;
            if (auto body = BodyOf(s, *player, slot, *kill)) bodies.insert_or_assign(player->id, std::move(*body));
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

} // namespace MatchLedger::Ui::Detail
