#include "Ui/MatchLedgerUiFightScene.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Anticheat/DeviceCatalogue.h"
#include "Anticheat/EquipPoints.h"
#include "Anticheat/FlashEventLayout.h"
#include "Assets/MatchLedgerObjectiveMap.h"
#include "FightView/MatchLedgerFightAim.h"
#include "FightView/MatchLedgerFightPayload.h"
#include "FightView/MatchLedgerMapEffects.h"
#include "FightView/MatchLedgerShotFlight.h"
#include "Model/MatchLedgerCameraPath.h"
#include "Model/MatchLedgerPlayOfTheGame.h"
#include "Product/MatchLedgerQuality.h"
#include "Product/MatchLedgerRuntime.h"
#include "Support/MatchLedgerCrew.h"
#include "Support/MatchLedgerFightProbe.h"
#include "Support/MatchLedgerMath.h"
#include "Ui/MatchLedgerUiAbilitySquares.h"
#include "Ui/MatchLedgerUiClipExport.h"
#include "Ui/MatchLedgerUiFightDeaths.h"
#include "Ui/MatchLedgerUiOutlines.h"
#include "Ui/MatchLedgerUiOwnActions.h"
#include "Ui/MatchLedgerUiScreenEffects.h"
#include "src/Game/ChampionNames.h"
#include "src/Overlay/ChampionPortraits.h"
#include "src/State/OverlayState.h"

namespace MatchLedger::Ui::Detail {

    const std::vector<PlayRow>& PlayRows(const Snapshot& s) {
        static std::vector<PlayRow> rows;
        static std::tuple<std::uint64_t, std::uintptr_t> readFor{};
        const auto plays = PlayOfTheGame::Read(s.streams.get());
        const auto reading = std::tuple(reinterpret_cast<std::uintptr_t>(s.streams.get()), reinterpret_cast<std::uintptr_t>(plays.get()));
        if (readFor == reading) return rows;
        readFor = reading;
        rows.clear();
        if (!plays) return rows;
        if (!s.active && !plays->match.empty()) rows.push_back({"Play of the game", plays->match.front(), true});
        if (plays->spans.size() < 2) return rows;
        for (std::size_t round = 0; round < plays->spans.size() && round < plays->rounds.size(); ++round) {
            if (s.active && plays->spans[round].going) continue;
            if (const auto* play = plays->RoundPlay(plays->rounds[round])) rows.push_back({"Play of round " + std::to_string(round + 1), *play});
        }
        return rows;
    }

    Fight PlayFight(const Snapshot& s, const PlayRow& row) {
        Fight fight;
        fight.start = row.play.start;
        fight.end = row.play.end;
        fight.firstKiller = row.play.player;
        fight.play = true;
        const int firstTeam = Sides(s).first;
        for (const auto& kill : s.killLog)
            if (const auto killer = s.players.find(kill.killer); killer != s.players.end() && kill.at >= fight.start && kill.at <= fight.end) ++fight.kills[killer->second.team == firstTeam ? 0 : 1];
        return fight;
    }

    bool PlayListed(const Snapshot& s, const PlayRow& row) {
        return s.players.contains(row.play.player) && !FightStillRunning(s, PlayFight(s, row));
    }

    const std::vector<FightEvent>& FightEvents(const Snapshot& s, const Fight& fight) {
        static std::vector<FightEvent> events;
        static std::tuple<std::uint64_t, std::int64_t, bool, double, std::size_t, std::size_t, double, double> readFor{};
        const auto reading = std::tuple(s.session, s.finishedAt, s.active, s.seconds, s.killLog.size(), s.ultimates.size(), fight.start, fight.end);
        if (readFor == reading) return events;
        readFor = reading;
        events.clear();
        for (const auto& kill : s.killLog)
            if (kill.at >= fight.start && kill.at <= fight.end) events.push_back({kill.at, FightEventKind::Kill, kill.killer, kill.victim, kill.where});
        for (const auto& use : s.ultimates) {
            if (use.at < fight.start - UltimatesLeadIn || use.at > fight.end) continue;
            if (const auto* player = PlayerById(s, use.player); player && HiddenWhileFightRuns(s, fight, *player)) continue;
            events.push_back({use.at, FightEventKind::Ultimate, use.player});
        }

        const auto [from, to] = FightWindow(fight);
        for (const auto& [id, player] : s.players) {
            // When an opponent is back in a running fight is as much a radar as where they are.
            if (HiddenWhileFightRuns(s, fight, player)) continue;
            // A player's first life is the start of the match, not a respawn.
            for (std::size_t life = 1; life < player.lives.size(); ++life) {
                const double at = player.lives[life].start;
                if (at >= from && at <= to) events.push_back({at, FightEventKind::Respawn, id});
            }
        }

        std::stable_sort(events.begin(), events.end(), [](const FightEvent& a, const FightEvent& b) { return a.at < b.at; });
        return events;
    }

    namespace {
        std::span<const FightEvent>::iterator FirstEventAt(std::span<const FightEvent> events, double time) {
            return std::lower_bound(events.begin(), events.end(), time, [](const FightEvent& event, double at) { return event.at < at; });
        }

    } // namespace

    std::span<const FightEvent> MarkedEvents(const Fight& fight, std::span<const FightEvent> events, double clock) {
        if (!fight.whole) return events;
        const auto first = FirstEventAt(events, clock - FightGapSeconds);
        return {first, std::upper_bound(first, events.end(), clock, [](double at, const FightEvent& event) { return at < event.at; })};
    }

    std::span<const FightEvent> EventsSoFar(std::span<const FightEvent> events, double clock) {
        return {events.begin(), std::upper_bound(events.begin(), events.end(), clock, [](double at, const FightEvent& event) { return at < event.at; })};
    }

    bool HasObjective(const Snapshot& s) {
        return s.streams && !s.streams->Objective().View().empty();
    }

    const std::vector<Playback::Moment>& FightMoments(const Snapshot& s, const Fight& fight) {
        static std::vector<Playback::Moment> moments;
        static std::tuple<std::uint64_t, std::int64_t, bool, double, std::size_t, std::size_t, double, double> readFor{};
        const auto objective = HasObjective(s) ? s.streams->Objective().View() : std::span<const ObjectiveRecord>{};
        const auto reading = std::tuple(s.session, s.finishedAt, s.active, s.seconds, s.points.size(), objective.size(), fight.start, fight.end);
        if (readFor == reading) return moments;
        readFor = reading;
        moments.clear();
        const auto [from, to] = FightWindow(fight);
        if (!objective.empty()) {
            Playback::ObjectiveMoments(objective, static_cast<float>(from), static_cast<float>(to), [](const Playback::Moment& moment) { moments.push_back(moment); });
        } else {
            for (const auto& point : s.points)
                if (point.at >= from && point.at <= to) moments.push_back({static_cast<float>(point.at), Playback::MomentKind::Scored, point.team});
        }
        return moments;
    }

    std::vector<double> SkipTargets(const Snapshot& s, const Fight& fight, const std::vector<Fight>& fights) {
        constexpr double KillLeadIn = 1.5, SameStop = 1;
        const auto [from, to] = FightWindow(fight);
        std::vector<double> targets;
        const bool objective = HasObjective(s);
        for (const auto& moment : FightMoments(s, fight))
            if (objective ? moment.kind == Playback::MomentKind::RoundStart || moment.kind == Playback::MomentKind::PushStart : moment.kind == Playback::MomentKind::Scored) targets.push_back(moment.at);
        for (const auto& each : fights)
            if (const double start = FightWindow(each).first; start >= from && start <= to) targets.push_back(start);
        if (fight.whole)
            for (const auto& kill : s.killLog)
                if (const double before = kill.at - KillLeadIn; before >= from && before <= to) targets.push_back(before);
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end(), [](double earlier, double later) { return later - earlier < SameStop; }), targets.end());
        return targets;
    }

    std::array<int, 2> KillsUntil(const Snapshot& s, const std::vector<FightEvent>& events, double clock) {
        std::array<int, 2> kills{};
        const int firstTeam = Sides(s).first;
        for (const auto& event : events) {
            if (event.at > clock) break;
            if (event.kind != FightEventKind::Kill) continue;
            if (const auto killer = s.players.find(event.player); killer != s.players.end()) ++kills[killer->second.team == firstTeam ? 0 : 1];
        }
        return kills;
    }

    bool KnownSpot(const Position& where) {
        return where.x != 0 || where.y != 0;
    }

    double EyeHeight(const Player& player) {
        // Most champions' value, for saves from before each player's own was kept.
        constexpr double TypicalEyeHeight = 50;
        return player.eyeHeight > 0 ? player.eyeHeight : TypicalEyeHeight;
    }

    namespace {
        // The player's weapon when it swings rather than shoots (ChampionAssets::DeviceView::swings), 0 otherwise. Its view
        // is asked for once and kept, as this is worked out for every player in every picture.
        int SwingingWeapon(std::span<const ShotRecord> shots) {
            thread_local std::map<int, bool> known;
            const auto weapon = std::find_if(shots.begin(), shots.end(), [](const ShotRecord& shot) { return shot.slot <= 1; });
            if (weapon == shots.end()) return 0;
            auto found = known.find(weapon->device);
            if (found == known.end()) {
                const auto view = ChampionAssets::ReadDeviceView(weapon->device);
                if (!view->known) {
                    ChampionAssets::RequestDeviceViews({&weapon->device, 1}, GameFiles::Priority::Normal);
                    return 0;
                }
                found = known.emplace(weapon->device, view->swings).first;
            }
            return found->second ? weapon->device : 0;
        }

        // Whom the payload moves in a match, null until its map is read.
        FightPose::PayloadRides* PayloadRidesOf(const Snapshot& s) {
            static std::map<std::weak_ptr<const Streams>, FightPose::PayloadRides, std::owner_less<>> known;
            if (const auto found = known.find(s.streams); found != known.end()) return &found->second;
            const auto map = ObjectiveMap::Get(s.map);
            if (!map) return nullptr;
            std::erase_if(known, [](const auto& match) { return match.first.expired(); });
            return &known.emplace(s.streams, FightPose::PayloadRides(map)).first->second;
        }
    } // namespace

    FightPose::Track TrackBetween(const Snapshot& s, int slot, double from, double to) {
        const int id = s.streams->PlayerIds()[static_cast<std::size_t>(slot)];
        const PlayerStreams& player = s.streams->Of(slot);
        const auto all = player.tracks.View();
        const auto points = Window(all, static_cast<float>(from), static_cast<float>(to));
        const auto first = static_cast<std::size_t>(points.data() - all.data());
        const auto who = s.players.find(id);
        FightPose::Track track{points, player.travelled.View().subspan(first, points.size()), player.aims.View(), player.shots.View(), player.meters.View(), who != s.players.end() ? static_cast<float>(EyeHeight(who->second)) : 0.0f, who != s.players.end() && who->second.local};
        track.exactAims = track.own || s.byServer;
        for (std::size_t ability = 0; ability < ChampionMoves::AbilitySlots; ++ability)
            track.uses[ability] = player.abilities[static_cast<std::size_t>(AbilityIndex(ChampionMoves::AbilityEquipSlotOf[ability]))].View();
        track.flash = s.streams->OwnFlash(static_cast<std::size_t>(slot));
        track.slot = static_cast<std::uint8_t>(slot);
        track.swingingDevice = SwingingWeapon(track.shots);
        track.kills = s.killLog;
        track.player = id;

        FightPose::PayloadRides* rides = PayloadRidesOf(s);
        if (const auto steps = rides ? rides->Of(static_cast<std::size_t>(slot), all, player.travelled.View(), s.streams->Objective().View()) : nullptr) {
            track.ownSteps = std::span(steps->points).subspan(first, points.size());
            track.travelled = std::span(steps->travelled).subspan(first, points.size());
            track.stepsHeld = steps;
        }
        return track;
    }

    std::map<int, FightPose::Track> FightTracks(const Snapshot& s, const Fight& fight) {
        std::map<int, FightPose::Track> tracks;
        if (!s.streams) return tracks;
        const auto [from, to] = FightWindow(fight);
        const auto ids = s.streams->PlayerIds();
        for (std::size_t slot = 0; slot < ids.size(); ++slot)
            if (auto track = TrackBetween(s, static_cast<int>(slot), from, to + LongestTrackGap); !track.points.empty()) tracks.emplace(ids[slot], std::move(track));
        return tracks;
    }

    namespace {
        // How far apart the points of a portal's jump and the game's word of it are recorded, at most.
        constexpr float PortalToldWithin = 0.3f;

        // How far a body went from one point to the next where that was faster than it runs, 0 anywhere else.
        double FastStep(const TrackRecord& from, const TrackRecord& to) {
            constexpr double FastMove = 2500;
            const double seconds = to.at - from.at;
            if (seconds <= 0 || seconds > LongestTrackGap) return 0;
            const double distance = std::hypot(to.x - from.x, to.y - from.y, to.z - from.z);
            return distance < FastMove * seconds ? 0 : distance;
        }

        // The point before the step a portal made, the fast one nearest to the game's word of it. Null for none.
        const TrackRecord* BeforePortal(const FightPose::Track& track, float told) {
            const auto points = Window(track.points, told - LongestTrackGap, told + LongestTrackGap);
            const TrackRecord* nearest = nullptr;
            float least = PortalToldWithin;
            for (std::size_t to = 1; to < points.size(); ++to) {
                const TrackRecord &before = points[to - 1], &after = points[to];
                const float away = std::max({before.at - told, told - after.at, 0.0f});
                if (away >= least || FastStep(before, after) == 0) continue;
                nearest = &before;
                least = away;
            }
            return nearest;
        }

        // When a body that went from one point to the next jumped there instead: through a portal, a teleport by its device, or a
        // move no body makes.
        std::optional<double> JumpOf(const FightPose::Track& track, const TrackRecord& from, const TrackRecord& to) {
            constexpr double LongestMove = 12000, Slack = 100, UseLead = 0.3, UseLag = 0.1;
            const double distance = FastStep(from, to);
            if (distance == 0) return std::nullopt;
            // The game turns the view in the same moment, which for the recording player too is the word's.
            for (const FlashRecord& event : Window(track.flash, from.at - PortalToldWithin, to.at + PortalToldWithin))
                if (LeavesPortal(event, track.slot) && BeforePortal(track, event.at) == &from) return std::clamp(event.at, from.at, to.at);
            if (distance > LongestMove * (to.at - from.at) + Slack) return (from.at + to.at) / 2;
            for (const auto& stream : track.uses)
                for (const AbilityRecord& use : Window(stream, static_cast<float>(from.at - UseLead), static_cast<float>(to.at + UseLag))) {
                    const auto code = static_cast<EventCode>(use.code);
                    if ((code == EventCode::Fire || code == EventCode::FireNoSim) && ChampionAssets::ReadDeviceView(use.device)->teleports) return std::clamp<double>(use.at, from.at, to.at);
                }
            return std::nullopt;
        }

        std::optional<Position> SnappedAt(const FightPose::Track& track, double time) {
            const auto& points = track.points;
            const auto next = std::upper_bound(points.begin(), points.end(), time, [](double at, const TrackRecord& point) { return at < point.at; });
            if (next == points.begin() || next == points.end()) return std::nullopt;
            const TrackRecord &from = next[-1], &to = *next;
            const auto jump = JumpOf(track, from, to);
            if (!jump) return std::nullopt;
            return time < *jump ? Position{from.x, from.y, from.z} : Position{to.x, to.y, to.z};
        }

        // The kill a life ended in, whose last point is up to 0.19 s before it.
        const KillEvent* KillAfter(const FightPose::Track& track, const TrackRecord& last) {
            const auto first = std::ranges::lower_bound(track.kills, last.at, {}, &KillEvent::at);
            const auto kill = std::find_if(first, track.kills.end(), [&](const KillEvent& each) { return each.victim == track.player || each.at > last.at + LongestTrackGap; });
            return kill != track.kills.end() && kill->at <= last.at + LongestTrackGap && KnownSpot(kill->where) ? &*kill : nullptr;
        }

        Position OnTheWayTo(const KillEvent& kill, const TrackRecord& last, double time) {
            const double mix = std::clamp((time - last.at) / (std::max)(0.001, kill.at - last.at), 0.0, 1.0);
            return {last.x + (kill.where.x - last.x) * mix, last.y + (kill.where.y - last.y) * mix, last.z + (kill.where.z - last.z) * mix};
        }

    } // namespace

    std::optional<FightPose::Fall> FallOffMap(const FightPose::Track& track, const Player& player, double clock) {
        const auto life = std::find_if(player.lives.rbegin(), player.lives.rend(), [clock](const Life& each) { return each.start <= clock; });
        if (life == player.lives.rend() || life == player.lives.rbegin() || life->killer) return std::nullopt;
        const TrackRecord* last = FightPose::PointAt(track, life->end);
        if (!last || last == track.points.data() || !(last->flags & TrackFalling) || life->end - last->at > LongestTrackGap) return std::nullopt;
        const TrackRecord& before = *(last - 1);
        const double seconds = last->at - before.at, onward = life->end - last->at;
        if (seconds <= 0 || seconds > LongestTrackGap) return std::nullopt;
        const Position speed{(last->x - before.x) / seconds, (last->y - before.y) / seconds, (last->z - before.z) / seconds};
        return FightPose::Fall{life->end, {last->x + speed.x * onward, last->y + speed.y * onward, last->z + speed.z * onward}, std::numeric_limits<double>::infinity(), speed};
    }

    bool JumpsBetween(const FightPose::Track& track, double from, double to) {
        if (to < from) std::swap(from, to);
        const auto& points = track.points;
        auto at = std::upper_bound(points.begin(), points.end(), from, [](double time, const TrackRecord& point) { return time < point.at; });
        if (at != points.begin()) --at;
        for (; at != points.end() && std::next(at) != points.end() && at->at < to; ++at)
            if (const auto jump = JumpOf(track, *at, *std::next(at)); jump && *jump > from && *jump <= to) return true;
        return false;
    }

    bool LeavesPortal(const FlashRecord& event, int slot) {
        constexpr std::uint8_t OutOfPortal = 9;
        return event.player == slot && static_cast<EventCode>(event.code) == EventCode::SpecialEffect && event.slot == OutOfPortal;
    }

    std::optional<FightWalker> BodyAt(const FightPose::Track& track, float clock) {
        if (track.fall && clock >= track.fall->killedAt) return FightWalker{track.fall->At(clock), static_cast<float>(track.points.back().yaw), static_cast<float>(track.points.back().pitch)};
        const TrackRecord* before = FightPose::PointAt(track, clock);
        if (!before || clock - before->at > LongestTrackGap) return std::nullopt;
        FightWalker walker{{before->x, before->y, before->z}, static_cast<float>(before->yaw), static_cast<float>(before->pitch)};
        walker.mayBeOnPawn = FightPose::MayBePossessed(*before) || (before != std::to_address(track.points.end() - 1) && FightPose::MayBePossessed(before[1]));
        if (before != std::to_address(track.points.end() - 1) && before[1].at <= clock + LongestTrackGap) {
            const TrackRecord& after = before[1];
            const float mix = (clock - before->at) / (std::max)(0.01f, after.at - before->at);
            if (const auto snapped = SnappedAt(track, clock)) {
                walker.at = *snapped;
            } else if (const auto curve = FightAim::PlaceAt(track.points, clock)) {
                walker.at = *curve;
            } else {
                walker.at.x += (after.x - before->x) * mix;
                walker.at.y += (after.y - before->y) * mix;
                walker.at.z += (after.z - before->z) * mix;
            }
            const float turn = std::remainder(static_cast<float>(after.yaw - before->yaw), 360.0f);
            walker.yaw += turn * mix;
            walker.pitch += static_cast<float>(after.pitch - before->pitch) * mix;
        } else if (const KillEvent* kill = KillAfter(track, *before)) {
            walker.at = OnTheWayTo(*kill, *before, clock);
        }
        return walker;
    }

    namespace {
        std::optional<FightWalker> Turned(std::optional<FightWalker> walker, const std::optional<FightAim::Aim>& toward) {
            if (walker && toward) {
                walker->yaw = toward->yaw;
                walker->pitch = toward->pitch;
            }
            return walker;
        }

    } // namespace

    std::optional<FightWalker> AimingBodyAt(const FightPose::Track& track, float clock) {
        return Turned(BodyAt(track, clock), FightAim::At(track, clock));
    }

    std::optional<FightWalker> FacingBodyAt(const FightPose::Track& track, float clock) {
        return Turned(BodyAt(track, clock), FightAim::FacingAt(track, clock));
    }

    std::optional<FightWalker> ShownBodyAt(const FightPose::Track& track, float clock, bool watched) {
        return watched ? AimingBodyAt(track, clock) : FacingBodyAt(track, clock);
    }

    std::optional<FightView::LightFade> LightFadeOf(const FightPose::Track& track, int player, double clock) {
        // A pawn's light environment looks again after its MinTimeBetweenFullUpdates, a second give or take. When isn't
        // recorded, so each player has a moment of their own, which also keeps the looks apart.
        constexpr double Every = 1;
        const double offset = std::remainder(player * 0.618034, Every);
        const double latest = std::floor((clock - offset) / Every) * Every + offset;
        const auto last = BodyAt(track, static_cast<float>(latest));
        if (!last) return std::nullopt;
        const auto before = BodyAt(track, static_cast<float>(latest - Every));
        return FightView::LightFade{before ? before->at : last->at, last->at, static_cast<float>((clock - latest) / Every)};
    }

    std::optional<FightEyes> EyesAt(const std::map<int, FightPose::Track>& tracks, const Player& player, double time) {
        const double eyeHeight = EyeHeight(player);
        const auto track = tracks.find(player.id);
        if (track == tracks.end()) return std::nullopt;
        const auto& points = track->second.points;
        auto place = FightAim::PlaceAt(points, time);
        if (place)
            if (const auto snapped = SnappedAt(track->second, time)) place = snapped;
        const auto aim = place ? FightAim::At(track->second, time) : std::nullopt;
        if (!aim) {
            if (points.empty()) return std::nullopt;
            const auto next = std::upper_bound(points.begin(), points.end(), time, [](double at, const TrackRecord& point) { return at < point.at; });
            const TrackRecord& nearest = next == points.begin() ? *next : next[-1];
            if (const KillEvent* kill = KillAfter(track->second, nearest)) {
                const Position at = OnTheWayTo(*kill, nearest, time);
                const auto looked = FightAim::At(track->second, (std::min)(time, kill->at));
                return FightEyes{{at.x, at.y, at.z + eyeHeight}, looked->yaw, looked->pitch, time > kill->at};
            }
            if (const auto fall = FallOffMap(track->second, player, time); fall && nearest.at <= fall->killedAt) {
                const double until = (std::min)(time, fall->killedAt), left = fall->killedAt - until;
                const auto looked = FightAim::At(track->second, until);
                return FightEyes{{fall->from.x - fall->speed.x * left, fall->from.y - fall->speed.y * left, fall->from.z - fall->speed.z * left + eyeHeight}, looked->yaw, looked->pitch, time > fall->killedAt};
            }
            return FightEyes{{nearest.x, nearest.y, nearest.z + eyeHeight}, static_cast<float>(nearest.yaw), static_cast<float>(nearest.pitch), true};
        }
        return FightEyes{{place->x, place->y, place->z + eyeHeight}, aim->yaw, aim->pitch, false};
    }

    Playback::BarShape BarOf(const Player& player, const VitalsRecord& vitals, float trail) {
        return Playback::BarOf(vitals, trail, player.champion == "Lillith");
    }

    const FightBar* BarOfPlayer(std::span<const FightBar> bars, int player) {
        const auto bar = std::find_if(bars.begin(), bars.end(), [player](const FightBar& each) { return each.player == player; });
        return bar == bars.end() ? nullptr : std::to_address(bar);
    }

    BarPlace PlaceBar(const FightBar& bar, ImVec2 anchor, float hudScale) {
        constexpr float StageWidth = 120, StageBarHeight = 9, StageAbove = 37, StageArmorAbove = 28, StageArmorHeight = 6;
        constexpr float StageNameAbove = 41.5f, StageNamePixels = 14, SmallestName = 9, NameAscent = 1.08f, StageCaratAbove = 20;
        BarPlace place;
        place.scale = Playback::OverlayScale(bar.distance, hudScale);
        place.width = std::round(StageWidth * place.scale);
        place.height = (std::max)(4.0f, std::round(StageBarHeight * place.scale));
        place.left = std::round(anchor.x - place.width * 0.5f);
        place.top = std::round(anchor.y - StageAbove * place.scale);
        place.armorHeight = bar.shape.armorRoom > 0 ? (std::max)(2.0f, std::round(StageArmorHeight * place.scale)) : 0;
        place.armorTop = (std::max)(std::round(anchor.y - StageArmorAbove * place.scale), place.top + place.height + 1);
        place.caratTop = anchor.y - StageCaratAbove * place.scale;
        place.namePixels = (std::max)(StageNamePixels * place.scale, (std::min)(StageNamePixels * Playback::DistanceScale(bar.distance), SmallestName));
        place.nameTop = anchor.y - StageNameAbove * place.scale - NameAscent * place.namePixels;
        return place;
    }

    bool FightHasHeight(const Snapshot& s, const Fight& fight) {
        const auto tracks = FightTracks(s, fight);
        return std::any_of(tracks.begin(), tracks.end(), [](const auto& each) { return each.second.points.front().z != 0; });
    }

    void AimCameraAtFight(const Snapshot& s, const Fight& fight, const std::vector<FightEvent>& events, float aspect) {
        const auto fights = fight.whole ? ReadFights(s) : std::vector<Fight>{};
        const auto [firstFrom, firstTo] = fights.empty() ? std::pair(-DBL_MAX, DBL_MAX) : FightWindow(fights.front());
        double minX = DBL_MAX, maxX = -DBL_MAX, minY = DBL_MAX, maxY = -DBL_MAX, minZ = DBL_MAX;
        for (const auto& event : events) {
            if (event.kind != FightEventKind::Kill || !KnownSpot(event.where) || event.at < firstFrom || event.at > firstTo) continue;
            minX = (std::min)(minX, event.where.x);
            maxX = (std::max)(maxX, event.where.x);
            minY = (std::min)(minY, event.where.y);
            maxY = (std::max)(maxY, event.where.y);
            minZ = (std::min)(minZ, event.where.z);
        }

        // Before the first kill, where the viewer's own team first stood: everyone's paths take in both spawns, from far over the map.
        const int team = LocalTeam(s);
        for (const auto& [id, track] : minX > maxX && fight.whole ? FightTracks(s, fight) : std::map<int, FightPose::Track>{}) {
            const Player* player = PlayerById(s, id);
            if (track.points.empty() || (team >= 0 && player && player->team != team)) continue;
            const auto& first = track.points.front();
            minX = (std::min)(minX, static_cast<double>(first.x));
            maxX = (std::max)(maxX, static_cast<double>(first.x));
            minY = (std::min)(minY, static_cast<double>(first.y));
            maxY = (std::max)(maxY, static_cast<double>(first.y));
            minZ = (std::min)(minZ, static_cast<double>(first.z));
        }
        if (minX > maxX) return;
        constexpr double SmallestSpan = 2200, Margin = 1.3;
        fightCamera = {};
        fightCamera.target = {(minX + maxX) * 0.5, (minY + maxY) * 0.5, minZ};
        fightCamera.distance = FightView::FitDistance((std::max)({maxX - minX, maxY - minY, SmallestSpan}) * Margin, aspect);
    }

    namespace {
        bool StepLockedDrag(MouseDragAnchor& drag, bool dragging, ImGuiMouseButton button, ImVec2& outDelta) {
            outDelta = {0.0f, 0.0f};
            if (!dragging || !Runtime::GameWindowFocused()) {
                drag.holding = false;
                return false;
            }
            if (!drag.holding) {
                drag.holding = true;
                drag.button = button;
                drag.pressedAt = ImGui::GetTime();
                drag.travel = 0.0f;
                Runtime::HoldCursorHere();
                return false;
            }
            const auto [dx, dy] = Runtime::ReturnCursor();
            outDelta = {static_cast<float>(dx), static_cast<float>(dy)};
            drag.travel += std::hypot(outDelta.x, outDelta.y);
            return dx != 0 || dy != 0;
        }

        void FlyCamera(bool steer) {
            FightProbe::Timed fightProbeFly(FightProbe::Current().fly);
            const auto& io = ImGui::GetIO();
            const bool menuOpen = overlayState.menuOpen.load(std::memory_order_acquire);
            bool escape = !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
            // It closes only what was opened last.
            if (escape && (photoMode || ClipExport::OpenedFullscreen())) {
                if (photoMode)
                    LeavePhotoMode();
                else
                    ClipExport::StopChoosing();
                if (!Flying()) return;
                escape = false;
            }

            // A screenshot tool may take the focus, which has to leave the picture as it is.
            if (escape || (!photoMode && !Runtime::GameWindowFocused()) || !menuOpen) {
                fightResumeFlying = !escape && !menuOpen;
                fightLeftFlyingAt = Platform::TickMs();
                flyDrag = {};
                fightFlying.store(false, std::memory_order_relaxed);
                return;
            }
            fightFlyingSeen.store(Platform::TickMs(), std::memory_order_relaxed);
            if (ImGui::GetMouseCursor() == ImGuiMouseCursor_None) ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
            if (fightWatching || !steer) {
                flyDrag.holding = false;
                return;
            }
            const bool activeCanvas = floatingTakesClicksId != 0 && ImGui::GetActiveID() == floatingTakesClicksId;
            const bool draggingCanvas = activeCanvas && (io.MouseDown[ImGuiMouseButton_Left] || io.MouseDown[ImGuiMouseButton_Right]);
            const ImGuiMouseButton dragButton = flyDrag.holding ? flyDrag.button : (io.MouseDown[ImGuiMouseButton_Right] ? ImGuiMouseButton_Right : ImGuiMouseButton_Left);
            ImVec2 dragDelta;
            if (StepLockedDrag(flyDrag, draggingCanvas, dragButton, dragDelta)) FightView::Look(fightCamera, dragDelta.x, dragDelta.y);
            const auto axis = [](ImGuiKey more, ImGuiKey less) { return (ImGui::IsKeyDown(more) ? 1.0f : 0.0f) - (ImGui::IsKeyDown(less) ? 1.0f : 0.0f); };
            constexpr float SlowestSpeed = 50, FastestSpeed = 8000, SpeedPerWheelStep = 1.2f, ZoomPerWheelStep = 0.93f, LongestStep = 0.05f;
            if (!floatingOverTimeline && io.MouseWheel != 0) {
                if (photoMode)
                    photoFieldOfView = std::clamp(photoFieldOfView * std::pow(ZoomPerWheelStep, io.MouseWheel), NarrowestPhotoFieldOfView, WidestFreeFieldOfView);
                else
                    fightFlySpeed = std::clamp(fightFlySpeed * std::pow(SpeedPerWheelStep, io.MouseWheel), SlowestSpeed, FastestSpeed);
            }
            const float boost = ImGui::IsKeyDown(ImGuiKey_LeftShift) ? 3.0f : ImGui::IsKeyDown(ImGuiKey_LeftCtrl) ? 0.25f : 1.0f;
            FightView::Fly(fightCamera, axis(ImGuiKey_W, ImGuiKey_S), axis(ImGuiKey_D, ImGuiKey_A), axis(ImGuiKey_E, ImGuiKey_Q), fightFlySpeed * boost * (std::min)(io.DeltaTime, LongestStep));
        }

    } // namespace

    int FightMarkAt(ImVec2 point) {
        const auto mark = std::find_if(fightMarks.rbegin(), fightMarks.rend(), [point](const FightMark& each) { return each.box.Contains(point); });
        return mark == fightMarks.rend() ? 0 : mark->player;
    }

    void TakeMouse() {
        previewDrag = {};
        flyDrag = {};
        fightFlyingSeen.store(Platform::TickMs(), std::memory_order_relaxed);
        fightFlying.store(true, std::memory_order_relaxed);
    }

    void LeaveFullscreen() {
        previewDrag = {};
        flyDrag = {};
        fightResumeFlying = photoMode = false;
        fightFlying.store(false, std::memory_order_relaxed);
    }

    void EnterPhotoMode() {
        // Long enough to read what the keys do.
        constexpr double FirstShownSeconds = 5;
        photoFromSmallView = !Flying();
        TakeMouse();
        photoMode = true;
        photoFieldOfView = FreeFieldOfView();
        photoControlsUntil = ImGui::GetTime() + FirstShownSeconds;
        fightPlaying = false;
    }

    void LeavePhotoMode() {
        photoMode = false;
        if (!photoFromSmallView) return;
        LeaveFullscreen();
        // At once: fading out it would show the fullscreen view, which wasn't open.
        fightFloating = 0;
    }

    void StopWatching() {
        LeaveFullscreen();
        fightWatching = 0;
    }

    void WatchPlayer(const Snapshot& s, const Fight& fight, int id) {
        const auto* player = PlayerById(s, id);
        if (!player || HiddenWhileFightRuns(s, fight, *player)) return;
        fightWatching = id;
        TakeMouse();
    }

    void MoveFightCamera(const Snapshot& s, const Fight& fight, ImVec2 at, ImVec2 pixels, bool pictureShows) {
        ImGui::SetCursorScreenPos(at);
        const bool released = ImGui::InvisibleButton("##turn", pixels, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
        const auto& io = ImGui::GetIO();
        if (ResumesFlying() && overlayState.menuOpen.load(std::memory_order_acquire)) {
            fightResumeFlying = false;
            if (pictureShows)
                TakeMouse();
            else
                photoMode = false;
        }
        if (fightFlying.load(std::memory_order_relaxed) && !Flying()) {
            fightFlying.store(false, std::memory_order_relaxed);
            photoMode = false;
        }
        if (Flying()) {
            previewDrag = {};
            previewCapturingKeys.store(false, std::memory_order_relaxed);
            FlyCamera(pictureShows);
            return;
        }
        if (!pictureShows) {
            previewDrag = {};
            previewCapturingKeys.store(false, std::memory_order_relaxed);
            if (released && io.MouseReleased[ImGuiMouseButton_Left]) TakeMouse();
            return;
        }

        const bool hovered = ImGui::IsItemHovered();
        const bool active = ImGui::IsItemActive();
        // Through someone's eyes the free camera stays where it is, as in the fullscreen view.
        const bool steer = !fightWatching;
        if (ImGui::IsItemActivated()) previewDrag.travel = 0.0f;
        if (hovered || active) {
            ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
            previewCapturingKeys.store(true, std::memory_order_relaxed);
            previewCapturingSeen.store(Platform::TickMs(), std::memory_order_relaxed);
        } else {
            previewCapturingKeys.store(false, std::memory_order_relaxed);
        }
        if ((hovered || active) && steer) {
            const auto axis = [](ImGuiKey more, ImGuiKey less) { return (ImGui::IsKeyDown(more) ? 1.0f : 0.0f) - (ImGui::IsKeyDown(less) ? 1.0f : 0.0f); };
            constexpr float SlowestSpeed = 50, FastestSpeed = 8000, SpeedPerWheelStep = 1.2f, LongestStep = 0.05f;
            if (io.MouseWheel != 0) {
                if (io.MouseDown[ImGuiMouseButton_Left] || ImGui::IsKeyDown(ImGuiKey_W) || ImGui::IsKeyDown(ImGuiKey_A) || ImGui::IsKeyDown(ImGuiKey_S) || ImGui::IsKeyDown(ImGuiKey_D)) {
                    fightFlySpeed = std::clamp(fightFlySpeed * std::pow(SpeedPerWheelStep, io.MouseWheel), SlowestSpeed, FastestSpeed);
                } else {
                    FightView::Zoom(fightCamera, io.MouseWheel);
                }
            }
            const float boost = ImGui::IsKeyDown(ImGuiKey_LeftShift) ? 3.0f : ImGui::IsKeyDown(ImGuiKey_LeftCtrl) ? 0.25f : 1.0f;
            FightView::Fly(fightCamera, axis(ImGuiKey_W, ImGuiKey_S), axis(ImGuiKey_D, ImGuiKey_A), axis(ImGuiKey_E, ImGuiKey_Q), fightFlySpeed * boost * (std::min)(io.DeltaTime, LongestStep));
        }

        const bool activeDrag = steer && active && (io.MouseDown[ImGuiMouseButton_Left] || io.MouseDown[ImGuiMouseButton_Right]);
        const ImGuiMouseButton dragButton = previewDrag.holding ? previewDrag.button : (io.MouseDown[ImGuiMouseButton_Right] ? ImGuiMouseButton_Right : ImGuiMouseButton_Left);
        const bool wasLeft = previewDrag.holding ? previewDrag.button == ImGuiMouseButton_Left : io.MouseReleased[ImGuiMouseButton_Left];
        const bool wasHolding = previewDrag.holding;
        ImVec2 dragDelta;
        if (StepLockedDrag(previewDrag, activeDrag, dragButton, dragDelta)) {
            if (previewDrag.button == ImGuiMouseButton_Left) {
                FightView::Look(fightCamera, dragDelta.x, dragDelta.y);
            } else if (io.KeyShift) {
                FightView::Pan(fightCamera, dragDelta.x, dragDelta.y, pixels.x);
            } else {
                FightView::Orbit(fightCamera, -dragDelta.x, dragDelta.y);
            }
        }

        constexpr float ClickSlopSq = 36.0f, ClickTravelMax = 6.0f;
        constexpr double ClickHoldMaxSeconds = 0.30;
        const bool singleClick = released && wasLeft && hovered && previewDrag.travel < ClickTravelMax && io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Left] < ClickSlopSq && (!wasHolding || ImGui::GetTime() - previewDrag.pressedAt < ClickHoldMaxSeconds);
        if (!activeDrag) previewDrag.travel = 0.0f;
        if (singleClick) TakeMouse();
    }

    void CheckWatching(const Snapshot& s, const Fight& fight) {
        if (!fightWatching) return;
        const auto* player = PlayerById(s, fightWatching);
        if (!player || HiddenWhileFightRuns(s, fight, *player)) StopWatching();
    }

    std::optional<Position> StandingAt(const FightPose::Track& track, float at) {
        const auto after = std::upper_bound(track.points.begin(), track.points.end(), at, [](float time, const TrackRecord& point) { return time < point.at; });
        const TrackRecord* later = after != track.points.end() ? &*after : nullptr;
        const TrackRecord* earlier = after != track.points.begin() ? &*std::prev(after) : nullptr;
        if (earlier && later && later->at - earlier->at <= LongestTrackGap) {
            const float mix = (at - earlier->at) / (std::max)(0.01f, later->at - earlier->at);
            return Position{earlier->x + (later->x - earlier->x) * mix, earlier->y + (later->y - earlier->y) * mix, earlier->z + (later->z - earlier->z) * mix};
        }

        const TrackRecord* nearest = earlier && at - earlier->at <= LongestTrackGap ? earlier : later && later->at - at <= LongestTrackGap ? later : nullptr;
        if (!nearest) return std::nullopt;
        return Position{nearest->x, nearest->y, nearest->z};
    }

    namespace {
        std::optional<Position> EyesWhenFired(const FightPose::Track& track, const Player& player, float at) {
            auto eyes = StandingAt(track, at);
            if (eyes) eyes->z += EyeHeight(player);
            return eyes;
        }

        struct ShotAim {
            Position eyes, end, along;
        };

        // `lead` is how long before its record the shot left them (ActionsLead).
        std::optional<ShotAim> AimOfShot(const FightPose::Track& track, const Player& player, const ShotRecord& shot, bool projectile = false, double lead = 0) {
            // Right in front of the eyes, the end is behind where a shot leaves.
            constexpr double ShortestReach = 30;
            // Some projectiles' Fire holds where the projectile spawned, not where it was aimed, as Betty's grenade launcher
            // and Hail of Bombs do: an end this near takes its way from the recorded aim, and reaches past any flight.
            constexpr double SpawnedNear = 150, AimedReach = 100000, Radians = 0.017453292519943295;
            const auto firedAt = static_cast<float>(shot.at - lead);
            const auto eyes = EyesWhenFired(track, player, firedAt);
            if (!eyes) return std::nullopt;
            const Position end{shot.x, shot.y, shot.z};
            const double reach = std::hypot(end.x - eyes->x, end.y - eyes->y, end.z - eyes->z);
            if (projectile && reach <= SpawnedNear) {
                const auto aim = FightAim::At(track, firedAt);
                if (!aim) return std::nullopt;
                const double yaw = aim->yaw * Radians, pitch = aim->pitch * Radians;
                const Position along{std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
                return ShotAim{*eyes, {eyes->x + along.x * AimedReach, eyes->y + along.y * AimedReach, eyes->z + along.z * AimedReach}, along};
            }
            if (reach <= ShortestReach) return std::nullopt;
            return ShotAim{*eyes, end, {(end.x - eyes->x) / reach, (end.y - eyes->y) / reach, (end.z - eyes->z) / reach}};
        }

        Position FromEyes(const ShotAim& aim, const std::array<float, 3>& offset) {
            const double level = (std::max)(std::hypot(aim.along.x, aim.along.y), 0.001);
            const Position right{-aim.along.y / level, aim.along.x / level, 0};
            const Position up{-aim.along.z * aim.along.x / level, -aim.along.z * aim.along.y / level, level};
            return {aim.eyes.x + aim.along.x * offset[0] + right.x * offset[1] + up.x * offset[2], aim.eyes.y + aim.along.y * offset[0] + right.y * offset[1] + up.y * offset[2], aim.eyes.z + aim.along.z * offset[0] + right.z * offset[1] + up.z * offset[2]};
        }

        constexpr std::array<float, 3> GuessedStart{30, 12, -14};

        // Whether what a shot hit lies past its weapon's muzzle. The game shows neither tracer nor hit of one that doesn't, as at
        // a wall right before the shooter (TgDeviceForm.PlayImpactEffects), and asks this long before the shot's own clip has
        // moved the weapon.
        constexpr double BeforeKick = 0.01;
        template<class SocketAt>
        bool PastMuzzle(const ShotAim& aim, const Position& end, const SocketAt& socketAt) {
            constexpr double LongestWeapon = 250; // From the eyes to its muzzle.
            const auto ahead = [&](const Position& from) { return (end.x - from.x) * aim.along.x + (end.y - from.y) * aim.along.y + (end.z - from.z) * aim.along.z; };
            return ahead(aim.eyes) > LongestWeapon || ahead(socketAt(ChampionAssets::FiringSocket).value_or(FromEyes(aim, GuessedStart))) > 0;
        }

        // One projectile of a fanned burst: the shot's aim turned about the vertical through the eyes, as
        // TgDevice_Kunai.GetAdjustedAim turns each of its burst before the projectile is aimed from where it spawns.
        ShotAim BurstAim(const ShotAim& aim, int each, const ShotFlight::Burst& burst) {
            if (burst.count <= 1) return aim;
            constexpr double Radians = 0.017453292519943295;
            const double turn = (each - burst.count / 2) * burst.degrees * Radians, c = std::cos(turn), s = std::sin(turn);
            const auto turned = [c, s](const Position& way) { return Position{way.x * c - way.y * s, way.x * s + way.y * c, way.z}; };
            const Position reach = turned({aim.end.x - aim.eyes.x, aim.end.y - aim.eyes.y, aim.end.z - aim.eyes.z});
            return {aim.eyes, {aim.eyes.x + reach.x, aim.eyes.y + reach.y, aim.eyes.z + reach.z}, turned(aim.along)};
        }

    } // namespace

    std::array<float, 3> AlongJoint(const float (&m)[3][4], const std::array<float, 3>& v) {
        return {m[0][1] * v[0] + m[0][2] * v[1] - m[0][0] * v[2], m[1][1] * v[0] + m[1][2] * v[1] - m[1][0] * v[2], m[2][1] * v[0] + m[2][2] * v[1] - m[2][0] * v[2]};
    }

    std::optional<Effects::Stand> SocketOnBody(const ChampionModel::Clips& clips, const ChampionModel::Pose& pose, const Position& where, float yawDegrees, float bodyScale, float feet, const ChampionAssets::MeshSocket& socket) {
        constexpr float UnitsPerModelMetre = 100;
        if (socket.joint.empty()) return std::nullopt;
        const auto rows = ChampionModel::JointMatrix(clips, pose, clips.FindJoint(socket.joint));
        if (!rows) return std::nullopt;
        const auto& m = rows->rows;
        const auto moved = AlongJoint(m, socket.offset);
        const std::array<float, 3> point{moved[0] / UnitsPerModelMetre + m[0][3], moved[1] / UnitsPerModelMetre + m[1][3], moved[2] / UnitsPerModelMetre + m[2][3]};
        const float yaw = yawDegrees * 0.017453292f, c = std::cos(yaw), sn = std::sin(yaw);
        const float scale = bodyScale * UnitsPerModelMetre;
        const Effects::Vec3 at{static_cast<float>(where.x) + scale * (sn * point[0] + c * point[2]), static_cast<float>(where.y) + scale * (sn * point[2] - c * point[0]), static_cast<float>(where.z) - feet + scale * point[1]};
        const auto pointing = [&](const std::array<float, 3>& axis) {
            const auto along = AlongJoint(m, axis);
            return Effects::Vec3{sn * along[0] + c * along[2], sn * along[2] - c * along[0], along[1]};
        };
        Effects::Vec3 facing = pointing(socket.facing);
        const float length = std::hypot(facing.x, facing.y, facing.z);
        if (length < 1e-6f) return std::nullopt;
        return Effects::Stand{at, {facing.x / length, facing.y / length, facing.z / length}, pointing(socket.up)};
    }

    std::optional<Effects::Stand> SocketOnModel(const ChampionAssets::Model& model, const ChampionModel::Clips& clips, const ChampionModel::Pose& pose, const Position& where, float yawDegrees, const ChampionAssets::MeshSocket& socket) {
        return SocketOnBody(clips, pose, where, yawDegrees, model.scale > 0 ? model.scale : 1, model.Feet(), socket);
    }

    ChampionModel::Pose IntroThenLoop(const ChampionModel::Clips& clips, int intro, int loop, float age) {
        const auto secondsOf = [&clips](int clip) { return clip < 0 ? 0.0f : clips.all[static_cast<std::size_t>(clip)].seconds; };
        ChampionModel::Pose pose;
        if (intro >= 0 && (age < secondsOf(intro) || loop < 0)) {
            pose.Add({intro, std::clamp(age, 0.0f, secondsOf(intro))});
        } else if (loop >= 0) {
            pose.Add({loop, secondsOf(loop) > 0 ? std::fmod(age - secondsOf(intro), secondsOf(loop)) : 0.0f});
        }
        return pose;
    }

    namespace {
        std::optional<FightView::Piece> RideAt(const ChampionAssets::Model& model, const FightPose::Doings& doings, const ChampionModel::Pose& pose, const Position& where, float yawDegrees, double clock) {
            constexpr std::size_t Ultimate = 3;
            constexpr double Degrees = 57.29577951308232;
            if (!model.ultimateRide || !model.clips || !pose.count) return std::nullopt;
            const auto socket = model.sockets.find(model.ultimateRideSocket);
            if (socket == model.sockets.end()) return std::nullopt;
            const auto& stream = doings.abilities[Ultimate];
            const auto use = FightPose::LatestUse(doings, Ultimate, static_cast<float>(clock));
            if (!use || clock >= use->end) return std::nullopt;
            const auto sinceStart = Window(stream, use->start, static_cast<float>(clock));
            if (std::any_of(sinceStart.begin(), sinceStart.end(), [](const AbilityRecord& record) { return record.code == static_cast<std::uint8_t>(EventCode::Fire); })) return std::nullopt;
            const auto placed = SocketOnModel(model, *model.clips, pose, where, yawDegrees, socket->second);
            if (!placed) return std::nullopt;
            const Effects::Vec3 at = placed->at, facing = placed->forward;
            FightView::Piece piece{model.ultimateRide, nullptr, {at.x, at.y, at.z}};
            piece.yaw = static_cast<float>(std::atan2(facing.y, facing.x) * Degrees);
            piece.pitch = static_cast<float>(std::asin(std::clamp(facing.z, -1.0f, 1.0f)) * Degrees);
            piece.scale = model.scale > 0 ? model.scale : 1;
            return piece;
        }

    } // namespace

    std::optional<Position> KeptSocket(const SocketKey& key, bool keep, const std::function<std::optional<Position>()>& work) {
        constexpr std::size_t MostKept = 4096;
        static std::mutex mutex;
        static std::map<SocketKey, std::optional<Position>> kept;
        if (!keep) return work();
        std::unique_lock lock(mutex);
        if (const auto known = kept.find(key); known != kept.end()) return known->second;
        lock.unlock();
        const auto at = work();
        lock.lock();
        if (kept.size() >= MostKept) kept.clear();
        return kept.emplace(key, at).first->second;
    }

    namespace {
        struct StandKey {
            double time = 0;
            int player = 0;
            float yaw = 0;
            float pitch = 0;
            float killedAt = 0;
            bool fallen = false;
            const ChampionAssets::Model* model = nullptr;
            const ChampionAssets::Emote* emote = nullptr;
            const TrackRecord* points = nullptr;
            bool operator==(const StandKey&) const = default;
        };

        // Of a few players each, so that threads at work on different ones seldom wait for each other.
        struct KeptStands {
            std::mutex mutex;
            std::deque<std::pair<StandKey, FightPose::Stand>> stands; // A deque, as references to them are handed out.
        };

        std::array<KeptStands, 32> standsInPicture;
    } // namespace

    const FightPose::Stand& StandInPicture(const ChampionAssets::Model& model, const FightPose::Track& track, const FightPose::Doings& doings, int player, double time, float yaw, float pitch, const ChampionAssets::Emote* emote, double lead) {
        const StandKey key{time, player, yaw, pitch, doings.killedAt, track.fall.has_value(), &model, emote, track.points.data()};
        auto& [mutex, stands] = standsInPicture[static_cast<unsigned>(player) % standsInPicture.size()];
        // Held while the stand is worked out: another thread that asks for it needs it just as soon.
        std::scoped_lock lock(mutex);
        const auto known = std::ranges::find(stands, key, &std::pair<StandKey, FightPose::Stand>::first);
        if (known != stands.end()) return known->second;
        return stands.emplace_back(key, FightPose::Choose(model, track, doings, player, time, yaw, pitch, emote, lead)).second;
    }

    namespace {
        std::optional<Position> BodySocketAt(const Snapshot& s, const Player& player, const FightPose::Track& track, const std::string& socket, double moment, bool keep) {
            const auto model = ChampionAssets::Read({player.profile, player.skin, player.weaponSkin, player.champion}).model;
            const auto found = model && model->clips ? model->sockets.find(socket) : ChampionAssets::MeshSockets::const_iterator();
            if (!model || !model->clips || found == model->sockets.end()) return std::nullopt;
            return KeptSocket({model.get(), track.points.data(), static_cast<float>(moment), 0.0f, socket}, keep, [&]() -> std::optional<Position> {
                const auto body = FacingBodyAt(track, static_cast<float>(moment));
                if (!body) return std::nullopt;
                const auto& stand = StandInPicture(*model, track, DoingsOf(s, player.id), player.id, moment, body->yaw, body->pitch, nullptr, ActionsLead(s, player.id));
                const auto placed = stand.pose.count ? SocketOnModel(*model, *model->clips, stand.pose, body->at, stand.yaw, found->second) : std::nullopt;
                if (!placed) return std::nullopt;
                return Position{placed->at.x, placed->at.y, placed->at.z};
            });
        }

        bool PrimaryShot(const ShotRecord& shot) {
            return shot.slot <= 1;
        }

        // Whether the shooter took the talent their champion's effects name for a change to their projectiles, as Sand Trap's
        // blast: its device is in their talent slot's stream, which holds that talent's records alone.
        bool TookTalent(const Snapshot& s, const Player& player, std::uint8_t shooter, int ChampionAssets::AbilityEffects::* which) {
            constexpr unsigned TalentEquipSlot = 26;
            const auto effects = ChampionAssets::ReadAbilityEffects(LookOf(player));
            if (!effects || !((*effects).*which) || !s.streams) return false;
            const auto talent = s.streams->Of(shooter).abilities[static_cast<std::size_t>(AbilityIndex(TalentEquipSlot))].View();
            return !talent.empty() && talent.front().device == (*effects).*which;
        }

        // Whether the shooter's projectiles go off without a blast, by the talent they hold.
        bool LosesBlast(const Snapshot& s, std::uint8_t shooter, const ChampionAssets::ShotStyle& style) {
            if (!style.blastlessEffects) return false;
            const auto held = HeldLoadouts(s.streams->Of(shooter).loadout.View());
            return !held.empty() && std::ranges::find(style.blastlessTalents, held.back().talent) != style.blastlessTalents.end();
        }

        // Whether a projectile shows its TalentBurst wherever it goes off.
        bool ThrownWithBurst(const Snapshot& s, const Player& player, std::uint8_t shooter, const ChampionAssets::ShotStyle& style, float firedAt) {
            if (!style.effects || style.effects->Of(Effects::Role::TalentBurst).empty()) return false;
            if (!(style.chargedFrom > 0)) return TookTalent(s, player, shooter, &ChampionAssets::AbilityEffects::burstTalent);
            const MeterRecord* meter = LastAt(s.streams->Of(shooter).meters.View(), firedAt);
            return meter && meter->meter >= style.chargedFrom;
        }

        constexpr double EffectTailSeconds = 2.5;

        // What a shot plays on the weapon in the watched player's hands.
        struct HandEffect {
            ChampionAssets::SocketEffect effect;
            float age = 0;
            float activeFor = 0;
            std::uint32_t seed = 0;
        };

        struct FightShots {
            std::vector<FightView::ShotShape> shapes;
            std::vector<FightView::Actor> posed;
            std::vector<ChampionAssets::Look> notLoaded; // Of what is posed.
            std::vector<Effects::Placement> effects;
            std::vector<HandEffect> onHands;
            std::vector<Threat> threats;
        };

    } // namespace

    Effects::Vec3 EffectVector(const Position& p) {
        return {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
    }

    bool PlaceSystems(std::span<const Effects::Placed> systems, Effects::Placement placement, std::vector<Effects::Placement>& out) {
        bool any = false;
        const float size = placement.scale;
        for (const auto& placed : systems) {
            const auto loaded = Effects::Read(placed.system);
            if (!loaded.system) continue;
            any = true;
            if (Effects::Over(*loaded.system, placement.age, placement.activeFor)) continue;
            placement.system = placed.system;
            placement.scale = placed.scale * size;
            placement.seed = placement.seed * 0x9e3779b9u + loaded.seed;
            out.push_back(placement);
        }
        return any;
    }

    namespace {
        bool PlaceEffects(const Effects::ShotEffects* effects, Effects::Role role, Effects::Placement placement, std::vector<Effects::Placement>& out) {
            return effects && PlaceSystems(effects->Of(role), placement, out);
        }

        bool HasSocket(const ChampionAssets::Hands* hands, const std::string& socket) {
            if (!hands) return false;
            const auto found = hands->sockets.find(socket);
            return found != hands->sockets.end() && !found->second.joint.empty();
        }

        // A shot's flash: on the socket whose turn it is, with that socket's own row where it has one. Guns that take no turns
        // flash from the muzzle and from every other socket with a row. `hands` are the shooter's own where the picture draws
        // them, and carry what flashes on them.
        void PlaceMuzzle(const Effects::ShotEffects& effects, std::span<const ChampionAssets::SocketRow> moreRows, const ChampionAssets::ShotStyle& style, bool own, const ChampionAssets::Hands* hands, std::size_t turn, Effects::Placement placed, const Position& otherwise, const std::function<std::optional<Position>(const std::string&)>& socketNow, FightShots& result) {
            const auto playOn = [&](const std::string& socket, const std::vector<Effects::Placed>& systems) {
                if (HasSocket(hands, socket)) {
                    for (const auto& system : systems)
                        result.onHands.push_back({{system, socket}, placed.age, placed.activeFor, placed.seed});
                    return;
                }
                placed.at = EffectVector(socketNow(socket).value_or(otherwise));
                PlaceSystems(systems, placed, result.effects);
            };
            const auto flashes = [](const ChampionAssets::SocketRow& row) { return row.role == Effects::Role::Muzzle; };
            if (!style.turnSockets.empty()) {
                const std::string& socket = style.turnSockets[turn % style.turnSockets.size()];
                const auto row = std::find_if(moreRows.begin(), moreRows.end(), [&](const ChampionAssets::SocketRow& each) { return flashes(each) && each.socket == socket; });
                playOn(socket, row != moreRows.end() ? row->systems : effects.Of(Effects::Role::Muzzle));
                return;
            }
            playOn((own ? style.ownSockets : style.sockets).muzzle, effects.Of(Effects::Role::Muzzle));
            for (const auto& row : moreRows) {
                if (!flashes(row)) continue;
                placed.seed ^= 0x2545f491u;
                playOn(row.socket, row.systems);
            }
        }

        // An instant shot's tracer from where it left the weapon to where it ended: a beam between the two, or at `speed`
        // above zero the tracer's system flown there on a projectile of its own, as the game flies Skye's bolts
        // (TgWeaponMeshActor.PlayTracerEffects), its trail behind it.
        void PlaceTracer(const Effects::ShotEffects* effects, Effects::Placement placed, const Position& start, const Position& end, float speed, std::vector<Effects::Placement>& out) {
            const Position way{end.x - start.x, end.y - start.y, end.z - start.z};
            const double length = std::sqrt(way.x * way.x + way.y * way.y + way.z * way.z);
            placed.at = EffectVector(start);
            placed.forward = EffectVector(way);
            if (speed > 0 && length > 1) {
                auto flight = std::make_shared<ShotFlight::Flight>();
                flight->legs.push_back({0, start, {way.x / length * speed, way.y / length * speed, way.z / length * speed}});
                flight->ends = static_cast<float>(length / speed);
                flight->stop = end;
                placed.activeFor = flight->ends;
                placed.flight = std::move(flight);
            } else {
                placed.target = EffectVector(end);
            }
            PlaceEffects(effects, Effects::Role::Tracer, placed, out);
        }

        // Io's healing arrows (TgDeviceForm_DruidRMB.Fire), only for a shot at an ally: a beam from the ally, whom it
        // follows, back to where the shot left her bow, which ends once the arrows reach them at the mode's speed.
        void PlaceHealingArrows(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& healer, const FightPose::Track& own, const ShotRecord& shot, const ChampionAssets::ShotStyle& style, const Effects::ShotEffects* effects, const std::optional<Position>& socket, Effects::Placement placed, std::vector<Effects::Placement>& out) {
            // The shot ends on the ally it was aimed at; m_vFireLocationOffset puts the bow's end this much lower. The arrows
            // reach the mode's range within half a second, and the beam's particles live 0.3 s after.
            constexpr double Near = 120, Lowered = 16;
            constexpr float LongestShown = 1;
            if (placed.age > LongestShown) return;
            const auto aim = AimOfShot(own, healer, shot);
            if (!aim || !(style.ballistics.speed > 0)) return;
            const FightPose::Track* ally = nullptr;
            std::optional<Position> allyWhenFired;
            double nearest = Near;
            for (const auto& [id, track] : tracks) {
                const Player* each = PlayerById(s, id);
                if (id == healer.id || !each || each->team != healer.team) continue;
                const auto at = StandingAt(track, shot.at);
                if (!at) continue;
                if (const double away = std::hypot(at->x - aim->end.x, at->y - aim->end.y, at->z - aim->end.z); away < nearest) {
                    nearest = away;
                    ally = &track;
                    allyWhenFired = at;
                }
            }
            if (!ally) return;
            const auto allyNow = StandingAt(*ally, shot.at + placed.age);
            if (!allyNow) return;
            Position bow = socket.value_or(FromEyes(*aim, GuessedStart));
            bow.z -= Lowered;
            placed.activeFor = static_cast<float>(std::hypot(allyWhenFired->x - bow.x, allyWhenFired->y - bow.y, allyWhenFired->z - bow.z)) / style.ballistics.speed;
            placed.at = EffectVector(*allyNow);
            placed.forward = {static_cast<float>(bow.x - allyNow->x), static_cast<float>(bow.y - allyNow->y), static_cast<float>(bow.z - allyNow->z)};
            placed.target = EffectVector(bow);
            PlaceEffects(effects, Effects::Role::Tracer, placed, out);
        }

        constexpr float LongestTether = 4;

        std::optional<std::pair<Position, Position>> TetherAt(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const FightPose::Track& own, std::uint8_t thrower, const ShotRecord& shot, const Position& launch, const std::optional<Position>& handNow, const ShotFlight::Flight& flight, float clock) {
            // A catch is flashed within a frame or two of the flight's end.
            constexpr float CatchSlack = 0.25f;
            const float since = clock - shot.at;
            if (since < 0) return std::nullopt;
            std::optional<float> ends;
            for (const auto& event : Window(s.streams->Flash().View(), shot.at, shot.at + LongestTether)) {
                const auto code = static_cast<EventCode>(event.code);
                if (event.player != thrower || event.slot != shot.slot || event.at <= shot.at) continue;
                if (code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) {
                    ends = event.at;
                    break;
                }
            }
            if (!ends) ends = shot.at + ((s.active || s.following) && s.seconds < shot.at + LongestTether ? LongestTether : flight.ends);
            if (clock >= *ends) return std::nullopt;
            Position hand = handNow.value_or(launch);
            if (const auto now = StandingAt(own, clock), then = StandingAt(own, shot.at); !handNow && now && then) hand = {launch.x + now->x - then->x, launch.y + now->y - then->y, launch.z + now->z - then->z};
            if (since < flight.ends) return std::pair{hand, ShotFlight::StateAt(flight, since).at};
            const auto ids = s.streams->PlayerIds();
            for (const auto& hit : Window(s.streams->Combat().View(), shot.at, shot.at + flight.ends + CatchSlack)) {
                if (hit.code != static_cast<std::uint8_t>(EventCode::Hit) || hit.source != thrower || hit.device != shot.device) continue;
                const Player* caught = hit.target < ids.size() ? PlayerById(s, ids[hit.target]) : nullptr;
                const auto track = caught && !HiddenWhileFightRuns(s, fight, *caught) ? tracks.find(caught->id) : tracks.end();
                const auto where = track != tracks.end() ? StandingAt(track->second, clock) : std::nullopt;
                return std::pair{hand, where.value_or(flight.stop)};
            }
            const float share = std::clamp((since - flight.ends) / (std::max)(0.01f, *ends - shot.at - flight.ends), 0.0f, 1.0f);
            const Position& stop = flight.stop;
            return std::pair{hand, Position{stop.x + (hand.x - stop.x) * share, stop.y + (hand.y - stop.y) * share, stop.z + (hand.z - stop.z) * share}};
        }

        bool InstantShotHit(const Streams& streams, std::uint8_t shooter, const ShotRecord& shot, const Position& end) {
            constexpr float Before = 0.05f, After = 0.3f;
            constexpr double Near = 120;
            for (const auto& hit : Window(streams.Combat().View(), shot.at - Before, shot.at + After)) {
                if (hit.code != static_cast<std::uint8_t>(EventCode::Hit) || hit.source != shooter || (shot.device && hit.device && hit.device != shot.device)) continue;
                if ((hit.x == 0 && hit.y == 0 && hit.z == 0) || std::hypot(hit.x - end.x, hit.y - end.y, hit.z - end.z) < Near) return true;
            }
            return false;
        }

        struct MapSurface {
            Position at;
            Effects::Vec3 normal;
        };

        // The map's surface where something that went this way (a unit vector) stopped, within a little of there.
        std::optional<MapSurface> SurfaceNear(const Position& stop, const Position& along) {
            constexpr double Reach = 48;
            const auto world = ShotFlight::WorldCollision();
            const auto on = [&](double way) { return Position{stop.x + along.x * way, stop.y + along.y * way, stop.z + along.z * way}; };
            const auto hit = world ? world->Trace(on(-Reach), on(Reach)) : std::nullopt;
            if (!hit) return std::nullopt;
            return MapSurface{on(Reach * (2 * hit->fraction - 1)), {hit->normal[0], hit->normal[1], hit->normal[2]}};
        }

        // Whether an instant shot went as far as it can without hitting anything.
        bool RanOut(const ShotAim& aim, float range) {
            constexpr double FullRange = 0.99;
            return range > 0 && std::hypot(aim.end.x - aim.eyes.x, aim.end.y - aim.eyes.y, aim.end.z - aim.eyes.z) >= range * FullRange;
        }

        std::optional<Effects::Vec3> SurfaceAt(const ShotAim& aim, float range) {
            constexpr std::size_t MostKept = 4096;
            const Position &end = aim.end, &along = aim.along;
            if (RanOut(aim, range)) return std::nullopt;
            const Effects::Vec3 back{static_cast<float>(-along.x), static_cast<float>(-along.y), static_cast<float>(-along.z)};
            const auto world = ShotFlight::WorldCollision();
            if (!world) return back;
            // A shot's end and way are the recording's and the map holds still, so each is traced once, not in every picture it shows in.
            using Traced = std::tuple<double, double, double, double, double, double>;
            static std::mutex mutex;
            static std::map<Traced, Effects::Vec3> traced;
            static const void* tracedIn = nullptr;
            std::scoped_lock lock(mutex);
            if (tracedIn != world.get() || traced.size() >= MostKept) {
                traced.clear();
                tracedIn = world.get();
            }
            const Traced key{end.x, end.y, end.z, along.x, along.y, along.z};
            if (const auto known = traced.find(key); known != traced.end()) return known->second;
            const auto surface = SurfaceNear(end, along);
            return traced.emplace(key, surface ? surface->normal : back).first->second;
        }

        using OwnSocketAt = std::function<std::optional<Position>(const std::string&, double, bool, bool)>;
        // Whether a player there at that second isn't to be seen by the eyes the picture is through.
        using UnseenAt = std::function<bool(int id, const Position& at, double clock)>;

    } // namespace

    ChampionAssets::Look LookOf(const Player& player) {
        return {player.profile, player.skin, player.weaponSkin, player.champion};
    }

    ChampionAssets::WornPiece WornDeployable(int type, const Player* owner) {
        constexpr int DeathStamp = 876;
        constexpr int CommonStamp = 23189; // Stands in for one that wasn't recorded.
        if (type == DeathStamp) return {type, owner && owner->deathStamp > 0 ? owner->deathStamp : CommonStamp};
        return owner ? ChampionAssets::WornPiece{type, owner->skin, owner->weaponSkin} : ChampionAssets::WornPiece{type};
    }

    namespace {
        bool RoleShows(const Effects::ShotEffects* effects, Effects::Role role, float age) {
            if (!effects) return false;
            for (const auto& placed : effects->Of(role))
                if (const auto loaded = Effects::Read(placed.system); loaded.system && !Effects::Over(*loaded.system, age, Effects::Placement().activeFor)) return true;
            return false;
        }

        // A player on a pawn they possess, as Imani on her dragon: the stretch of their points that are the pawn's, the
        // pawn as their weapon's skin wears it (the dragon is one of the weapon's assemblies), and their own model.
        struct Possessed {
            FightPose::Possession span;
            ChampionAssets::Look pawn;
            std::shared_ptr<const ChampionAssets::Model> own;
            double diesAt = DBL_MAX;
            // From their own body's last point, where the track holds it, until the first point that is theirs again.
            std::pair<float, float> Times(const FightPose::Track& track) const {
                return {span.body ? span.body->at : track.points[span.first].at, span.until};
            }
        };

        // At a moment, from their own body's last point before the pawn's first. Nothing is read for a player whose
        // points don't look it.
        std::optional<Possessed> PossessedAt(const Player& player, const FightPose::Track& track, double moment) {
            const TrackRecord* const point = FightPose::PointAt(track, moment);
            if (!point) return std::nullopt;
            const bool onPawn = FightPose::MayBePossessed(*point);
            const TrackRecord* const next = point + 1;
            if (!onPawn && (next == std::to_address(track.points.end()) || !FightPose::MayBePossessed(*next))) return std::nullopt;
            auto own = ChampionAssets::Read(LookOf(player)).model;
            if (!own || !own->possessedBot) return std::nullopt;
            const auto span = FightPose::PossessionAt(track.points, onPawn ? point->at : next->at);
            if (!span || (!onPawn && span->body != point)) return std::nullopt;
            return Possessed{*span, {own->possessedBot, player.weaponSkin, 0, {}}, std::move(own)};
        }

        // The pawn they possessed while its death plays, which ends with it gone. It is killed as they are back in their own body
        // (TgPawn_Imani.EndDragonMode), or with that.
        std::optional<Possessed> DyingPawnAt(const Player& player, const ChampionAssets::Model& own, const FightPose::Track& track, double moment, double killedAt) {
            if (!own.possessedBot) return std::nullopt;
            const auto pawn = ChampionAssets::Read({own.possessedBot, player.weaponSkin, 0, {}}).model;
            const int death = pawn && pawn->clips ? pawn->moves.stance.death : -1;
            if (death < 0) return std::nullopt;
            const double lasts = pawn->clips->all[static_cast<std::size_t>(death)].seconds;
            auto possessed = PossessedAt(player, track, moment - lasts);
            if (!possessed) return std::nullopt;
            possessed->diesAt = (std::min<double>)(possessed->span.until, killedAt);
            return moment >= possessed->diesAt && moment < possessed->diesAt + lasts ? possessed : std::nullopt;
        }

        // The pawn as it stands at a moment: its own place, where its mesh is, which the game puts ahead of that
        // (Model::ahead), and its pose once its model is read. None before its first point.
        struct PawnStand {
            Position place, where;
            float yaw = 0, pitch = 0;
            ChampionModel::Pose pose;
            std::shared_ptr<const ChampionAssets::Model> model;
        };

        std::optional<PawnStand> PawnStandAt(const Snapshot& s, const Player& player, const FightPose::Track& track, const Possessed& possessed, double clock) {
            constexpr double Radians = 0.017453292519943295;
            // Its own points alone, so nothing is read across to the body's on either side.
            const std::size_t count = possessed.span.last - possessed.span.first + 1;
            FightPose::Track own = track;
            own.points = track.points.subspan(possessed.span.first, count);
            own.travelled = track.travelled.subspan(possessed.span.first, count);
            own.ownSteps = {};
            own.aims = {};
            own.uses = {};
            if (clock >= possessed.diesAt)
                if (const auto last = BodyAt(own, static_cast<float>(possessed.diesAt))) own.fall = {possessed.diesAt, last->at};
            const auto body = BodyAt(own, static_cast<float>(clock));
            if (!body) return std::nullopt;
            PawnStand stand{body->at, body->at, body->yaw, body->pitch};
            stand.model = ChampionAssets::Read(possessed.pawn).model;
            if (!stand.model || !stand.model->clips) return stand;
            // The champion's abilities are their own body's.
            FightPose::Doings doings = DoingsOf(s, player.id);
            doings.abilities = {};
            const auto chosen = FightPose::ChooseArrived(*stand.model, own, doings, player.id, clock, static_cast<float>(clock) - own.points.front().at, body->yaw, body->pitch, ActionsLead(s, player.id));
            stand.pose = chosen.pose;
            stand.yaw = chosen.yaw;
            stand.where.x += std::cos(stand.yaw * Radians) * stand.model->ahead;
            stand.where.y += std::sin(stand.yaw * Radians) * stand.model->ahead;
            return stand;
        }

        // The game's camera on a possessed pawn (TgCameraModule_ThirdPerson.Apply3pCamTranslationOffsets, then the
        // pawn's GetCamLocationOffset): it sits where the skeleton's EffectsSocket bone lies from its CamPivot_bn, swung
        // about the pivot with the view, whose pitch the pawn's class holds within its limits, in the view the class
        // locks. None for a pawn without those bones, or not posed yet.
        std::optional<FightView::Camera> PawnCamera(const Snapshot& s, const Player& player, const PawnStand& stand, double clock) {
            constexpr double Radians = 0.017453292519943295;
            if (!stand.pose.count || !stand.model->possessed) return std::nullopt;
            const auto& model = *stand.model;
            const auto bone = [&](const char* name) { return SocketOnModel(model, *model.clips, stand.pose, stand.where, stand.yaw, {name}); };
            const auto pivot = bone("campivot_bn"), seat = bone("effectssocket");
            if (!pivot || !seat) return std::nullopt;
            const double turn = stand.yaw * Radians;
            const double x = seat->at.x - pivot->at.x, y = seat->at.y - pivot->at.y;
            const std::array<double, 3> offset{x * std::cos(turn) + y * std::sin(turn), y * std::cos(turn) - x * std::sin(turn), seat->at.z - pivot->at.z};
            const Position about{pivot->at.x, pivot->at.y, pivot->at.z};
            const float swing = std::clamp(stand.pitch, model.possessed->lowestPitch, model.possessed->highestPitch);
            auto camera = FightView::ThroughEyes(FightView::EyeOf(CameraFrom(s, player, clock, about, about, stand.yaw, swing, offset)), stand.yaw, stand.pitch);
            camera.fieldOfView = model.possessed->fieldOfView;
            return camera;
        }

        // The pawn's breath while it fires (TgWeaponMeshActor_ImaniDragonInhand.UpdateFireAimedFX): its FireAimed rows on
        // their sockets, turned to where the shot's trace ended (GetAnimationCorrectedAim traces the weapon's range from
        // the shot's own start and aims each row from its socket at the end), which the recording keeps as the shot's
        // end. `from` is when the pawn's first point came.
        void PlaceBreath(std::span<const ShotRecord> all, int player, const Possessed& possessed, const PawnStand& stand, float from, float clock, Effects::Relation relation, bool mayLoad, std::vector<Effects::Placement>& out) {
            constexpr float RunGap = 0.3f, AfterLast = 0.15f;
            if (!stand.pose.count) return;
            if (mayLoad) ChampionAssets::RequestAbilityEffects(possessed.pawn);
            const auto rows = ChampionAssets::ReadAbilityEffects(possessed.pawn);
            const ShotRecord* const last = LastAt(all, clock);
            if (!rows || rows->fireAimed.empty() || !last || last->at < from || !PrimaryShot(*last)) return;
            const ShotRecord *first = last, *end = last;
            const ShotRecord* const allEnd = all.data() + all.size();
            for (const ShotRecord* each = last; each != all.data() && (each - 1)->at >= from && first->at - (each - 1)->at <= RunGap;)
                if (PrimaryShot(*--each)) first = each;
            for (const ShotRecord* each = last + 1; each != allEnd && each->at - end->at <= RunGap; ++each)
                if (PrimaryShot(*each)) end = each;
            // Between two shots the aim goes on to the next one's.
            Position target{last->x, last->y, last->z};
            if (const ShotRecord* next = last + 1; next != allEnd && PrimaryShot(*next) && next->at - last->at <= RunGap) {
                const double share = std::clamp((clock - last->at) / (std::max)(0.001f, next->at - last->at), 0.0f, 1.0f);
                target = {target.x + (next->x - target.x) * share, target.y + (next->y - target.y) * share, target.z + (next->z - target.z) * share};
            }

            for (std::size_t each = 0; each < rows->fireAimed.size(); ++each) {
                const auto& effect = rows->fireAimed[each];
                if (mayLoad && Effects::Read(effect.placed.system).status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1));
                const auto socket = SocketOnModel(*stand.model, *stand.model->clips, stand.pose, stand.where, stand.yaw, effect.onMesh);
                if (!socket) continue;
                const Effects::Vec3 at = socket->at, toward{static_cast<float>(target.x) - at.x, static_cast<float>(target.y) - at.y, static_cast<float>(target.z) - at.z};
                const auto seed = static_cast<std::uint32_t>(player) * 2654435761u ^ static_cast<std::uint32_t>(first - all.data()) ^ static_cast<std::uint32_t>(0x7000 + each);
                AddEffects(std::span(&effect.placed, 1), {at, toward}, clock - first->at, end->at - first->at + AfterLast, 1, seed, relation, out);
            }
        }

    } // namespace

    int PlayerOfSlot(const Snapshot& s, std::uint8_t slot) {
        const auto ids = s.streams->PlayerIds();
        return slot < ids.size() ? ids[slot] : 0;
    }

    int SlotOfPlayer(const Snapshot& s, int player) {
        const auto ids = s.streams->PlayerIds();
        const auto found = std::find(ids.begin(), ids.end(), player);
        return found == ids.end() ? -1 : static_cast<int>(found - ids.begin());
    }

    bool HitCode(const CombatRecord& record) {
        return record.code == static_cast<std::uint8_t>(EventCode::Hit);
    }

    namespace {
        struct PelletEnd {
            Position end;
            Effects::Vec3 facing;
            Effects::Role role = Effects::Role::Fizzle;
        };

        struct Volley {
            float at = 0;
            int device = 0;
            std::vector<PelletEnd> pellets;
        };

        const PelletRecord* RecordedPellets(const PlayerStreams& player, const ShotRecord& shot) {
            constexpr float SameMoment = 0.001f;
            const unsigned slot = shot.slot ? shot.slot : 1;
            for (const auto& volley : Window(player.pellets.View(), shot.at - SameMoment, shot.at + SameMoment))
                if (volley.count && volley.slot == slot) return &volley;
            return nullptr;
        }

        unsigned FlashedPellets(const Streams& streams, std::uint8_t shooter, const ShotRecord& shot) {
            constexpr float Near = 0.1f;
            const unsigned slot = shot.slot ? shot.slot : 1;
            const FlashRecord* nearest = nullptr;
            for (const auto& event : Window(streams.Flash().View(), shot.at - Near, shot.at + Near))
                if (event.player == shooter && event.code == static_cast<std::uint8_t>(EventCode::FireMulti) && event.slot == slot && event.mode == shot.mode && (!nearest || std::abs(event.at - shot.at) < std::abs(nearest->at - shot.at))) nearest = &event;
            return nearest ? (std::min)(nearest->packed >> 24, static_cast<unsigned>(MostPellets)) : 0;
        }

        std::size_t DrawnBefore(std::span<const PelletRecord> volleys, const PelletRecord& volley) {
            constexpr std::size_t FurthestBack = 8;
            std::size_t drawn = 0;
            for (std::size_t back = 1; back <= FurthestBack && &volley - volleys.data() >= static_cast<std::ptrdiff_t>(back); ++back) {
                const auto& earlier = (&volley)[-static_cast<std::ptrdiff_t>(back)];
                if (earlier.slot != volley.slot) continue;
                if (earlier.seed != volley.seed) break;
                drawn += earlier.count;
            }
            return drawn;
        }

        std::optional<double> IntoBody(const Position& start, const Position& way, const Position& body, double reach) {
            constexpr double Radius = 43, HalfHeight = 68;
            const double dx = start.x - body.x, dy = start.y - body.y;
            const double a = way.x * way.x + way.y * way.y, b = dx * way.x + dy * way.y, c = dx * dx + dy * dy - Radius * Radius;
            double t = 0;
            if (c > 0) {
                const double square = b * b - a * c;
                if (a < 1e-9 || square < 0) return std::nullopt;
                t = (-b - std::sqrt(square)) / a;
            }
            if (t < 0 || t > reach || std::abs(start.z + way.z * t - body.z) > HalfHeight) return std::nullopt;
            return t;
        }

        bool OnBody(const Position& end, const Position& body) {
            constexpr double Across = 43 + 24, Up = 68 + 24;
            return std::hypot(end.x - body.x, end.y - body.y) <= Across && std::abs(end.z - body.z) <= Up;
        }

        std::shared_ptr<const Volley> VolleyAt(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, std::uint8_t shooter, const ShotRecord& shot, std::size_t index, const ShotAim& aim, const ChampionAssets::ShotStyle& style) {
            constexpr std::size_t MostKept = 2048;
            constexpr float HitsBefore = 0.05f, HitsAfter = 0.3f, Settled = 0.5f;
            constexpr double ShortTrace = 3;
            using Key = std::tuple<const void*, std::uint8_t, std::size_t>;
            static std::mutex mutex;
            static std::map<Key, std::shared_ptr<const Volley>> kept;
            const Key key{s.streams.get(), shooter, index};
            std::unique_lock lock(mutex);
            if (const auto known = kept.find(key); known != kept.end() && known->second->at == shot.at && known->second->device == shot.device) return known->second;
            lock.unlock();
            const auto& player = s.streams->Of(shooter);
            const PelletRecord* recorded = RecordedPellets(player, shot);
            const unsigned count = recorded ? (std::min)(static_cast<unsigned>(recorded->count), static_cast<unsigned>(MostPellets)) : FlashedPellets(*s.streams, shooter, shot);
            if (!count) return nullptr;
            const auto world = ShotFlight::WorldCollision();
            const double range = recorded && recorded->range > 0 ? recorded->range : style.ballistics.range;
            const Position start = recorded ? Position{recorded->x, recorded->y, recorded->z} : aim.eyes;
            const Position toEnd{shot.x - start.x, shot.y - start.y, shot.z - start.z};
            std::vector<Position> ways;
            if (recorded) {
                const auto volleys = player.pellets.View();
                ways = Pellets::Directions(toEnd, count, recorded->seed, DrawnBefore(volleys, *recorded), {recorded->spread * 0.001f, style.spread.tendency}, Pellets::KnownRandoms());
            } else {
                const auto seed = static_cast<std::int32_t>((shooter + 1u) * 0x9e3779b9u ^ static_cast<std::uint32_t>(index) * 0x85ebca6bu);
                ways = Pellets::Directions(toEnd, count, seed, 0, style.spread, Pellets::KnownRandoms());
            }

            struct Victim {
                Position body, hit;
                bool hitPlaced = false, taken = false;
            };

            std::vector<Victim> victims;
            // What else the shot hit, as deployables and shields, by where: each taken as a disc facing the shooter there.
            std::vector<Position> obstacles;
            for (const auto& record : Window(s.streams->Combat().View(), shot.at - HitsBefore, shot.at + HitsAfter)) {
                if (!HitCode(record) || record.source != shooter || (shot.device && record.device && record.device != shot.device)) continue;
                if (record.target == NoStreamPlayer) {
                    if (record.x != 0 || record.y != 0 || record.z != 0) obstacles.push_back({record.x, record.y, record.z});
                    continue;
                }
                const Player* hit = PlayerById(s, PlayerOfSlot(s, record.target));
                const auto track = hit && !HiddenWhileFightRuns(s, fight, *hit) ? tracks.find(hit->id) : tracks.end();
                const auto body = track != tracks.end() ? StandingAt(track->second, shot.at) : std::nullopt;
                if (body) victims.push_back({*body, {record.x, record.y, record.z}, record.x != 0 || record.y != 0 || record.z != 0});
            }
            const auto along = [](const Position& from, const Position& way, double length) { return Position{from.x + way.x * length, from.y + way.y * length, from.z + way.z * length}; };
            const auto back = [](const Position& way) { return Effects::Vec3{static_cast<float>(-way.x), static_cast<float>(-way.y), static_cast<float>(-way.z)}; };
            const auto trace = [&world, &along](const Position& from, const Position& way, double length) -> std::optional<std::pair<Position, Effects::Vec3>> {
                const auto hit = world ? world->Trace(from, along(from, way, length)) : std::nullopt;
                if (!hit) return std::nullopt;
                return std::pair{along(from, way, length * hit->fraction), Effects::Vec3{hit->normal[0], hit->normal[1], hit->normal[2]}};
            };

            const double missed = Pellets::Reach(Pellets::MissedByte + 1, static_cast<float>(range)), on = Pellets::TraceOn(static_cast<float>(range));
            const double shotLength = std::hypot(toEnd.x, toEnd.y, toEnd.z);
            const Position facing = shotLength > 0 ? Position{toEnd.x / shotLength, toEnd.y / shotLength, toEnd.z / shotLength} : aim.along;
            // Where a pellet crosses an obstacle's disc, if it does.
            const auto throughObstacle = [&](const Position& way, const Position& obstacle) -> std::optional<double> {
                constexpr double DiscRadius = 150;
                const double ahead = way.x * facing.x + way.y * facing.y + way.z * facing.z;
                if (ahead <= 0) return std::nullopt;
                const double t = ((obstacle.x - start.x) * facing.x + (obstacle.y - start.y) * facing.y + (obstacle.z - start.z) * facing.z) / ahead;
                const Position crossing = along(start, way, t);
                if (t <= 0 || std::hypot(crossing.x - obstacle.x, crossing.y - obstacle.y, crossing.z - obstacle.z) > DiscRadius) return std::nullopt;
                return t;
            };

            auto volley = std::make_shared<Volley>();
            volley->at = shot.at;
            volley->device = shot.device;
            for (std::size_t pellet = 0; pellet < ways.size(); ++pellet) {
                const Position& way = ways[pellet];
                PelletEnd end{{}, back(way), Effects::Role::Fizzle};
                if (recorded) {
                    constexpr double NearObstacle = 60;
                    const std::uint8_t reach = recorded->reaches[pellet];
                    const double length = Pellets::Reach(reach, recorded->range);
                    end.end = along(start, way, length);
                    const auto onObstacle = [&](const Position& obstacle) {
                        const auto crossing = throughObstacle(way, obstacle);
                        return crossing && std::abs(*crossing - length) <= NearObstacle + 2 * range / 255;
                    };
                    if (std::any_of(victims.begin(), victims.end(), [&end](const Victim& victim) { return OnBody(end.end, victim.body); }) || (reach < Pellets::MissedByte && std::any_of(obstacles.begin(), obstacles.end(), onObstacle))) {
                        end.role = Effects::Role::Hit;
                    } else if (const auto surface = trace(end.end, way, reach >= Pellets::MissedByte ? on : ShortTrace * range / 255)) {
                        end = {surface->first, surface->second, Effects::Role::Impact};
                    } else if (reach < Pellets::MissedByte) {
                        // Stopped by what the map's collision lacks: props, plants, deployables.
                        end.role = Effects::Role::Impact;
                    }
                } else {
                    const auto surface = trace(start, way, missed + on);
                    double stopped = surface ? std::hypot(surface->first.x - start.x, surface->first.y - start.y, surface->first.z - start.z) : missed;
                    for (auto& victim : victims)
                        if (const auto into = IntoBody(start, way, victim.body, (std::min)(stopped, range)); into && *into < stopped) {
                            stopped = *into;
                            end.role = Effects::Role::Hit;
                            victim.taken = true;
                        }
                    for (const auto& obstacle : obstacles)
                        if (const auto crossing = throughObstacle(way, obstacle); crossing && *crossing < stopped && *crossing <= range) {
                            stopped = *crossing;
                            end.role = Effects::Role::Hit;
                        }
                    end.end = along(start, way, stopped);
                    if (end.role != Effects::Role::Hit && surface) end = {surface->first, surface->second, Effects::Role::Impact};
                }
                volley->pellets.push_back(end);
            }

            // Of an older recording's pellets, the nearest to the way to each player hit by none lands on them.
            for (const auto& victim : victims) {
                if (recorded || victim.taken || volley->pellets.empty()) continue;
                const Position target = victim.hitPlaced ? victim.hit : victim.body;
                const double length = std::hypot(target.x - start.x, target.y - start.y, target.z - start.z);
                if (!(length > 0)) continue;
                std::optional<std::size_t> nearest;
                double best = -2;
                for (std::size_t pellet = 0; pellet < ways.size(); ++pellet) {
                    const double toward = (ways[pellet].x * (target.x - start.x) + ways[pellet].y * (target.y - start.y) + ways[pellet].z * (target.z - start.z)) / length;
                    if (toward > best && volley->pellets[pellet].role != Effects::Role::Hit) best = toward, nearest = pellet;
                }
                if (nearest) volley->pellets[*nearest] = {target, back(ways[*nearest]), Effects::Role::Hit};
            }
            if (world && !((s.active || s.following) && s.seconds < shot.at + Settled)) {
                lock.lock();
                if (kept.size() >= MostKept) kept.clear();
                kept[key] = volley;
            }
            return volley;
        }

        struct LoopSpan {
            float from = 0;
            float until = 0;
        };

        // How long the firing loop around a shot plays: every shot turns it on (TgWeaponMeshActor.PlayFireFx) and only the
        // device's stop turns it off (StopFireEffects). Without a recorded stop it ends once the next shot is overdue.
        LoopSpan LoopAround(const Streams& streams, std::uint8_t shooter, const ShotRecord& shot) {
            constexpr float Overdue = 0.15f;
            const unsigned slot = shot.slot ? shot.slot : 1;
            const auto events = streams.OwnFlash(shooter);
            const auto ofDevice = [&](const FlashRecord& event) { return event.player == shooter && event.slot == slot; };
            const auto stops = [](const FlashRecord& event) { return event.code == static_cast<std::uint8_t>(EventCode::Stop); };
            const auto fires = [&shot](const FlashRecord& event) {
                const auto code = static_cast<EventCode>(event.code);
                return event.mode == shot.mode && (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti);
            };

            // Matches saved until 13 November 2026 have a shot and its own event up to this far apart, later ones none.
            constexpr float SameShot = 0.03f;
            const auto offShot = [&shot](const FlashRecord& event) { return std::abs(event.at - shot.at); };
            auto fired = events.end();
            for (auto event = std::ranges::lower_bound(events, shot.at - SameShot, {}, &FlashRecord::at); event != events.end() && event->at <= shot.at + SameShot; ++event)
                if (ofDevice(*event) && fires(*event) && (fired == events.end() || offShot(*event) < offShot(*fired))) fired = event;
            if (fired == events.end()) return {shot.at, shot.at + Overdue};

            LoopSpan span{fired->at, fired->at + Overdue};
            for (auto event = fired; event != events.begin();) {
                --event;
                if (!ofDevice(*event)) continue;
                if (stops(*event)) break;
                if (!fires(*event)) continue;
                if (span.from - event->at > event->value + Overdue) break;
                span.from = event->at;
            }

            for (auto event = fired; event != events.end(); ++event) {
                if (!ofDevice(*event)) continue;
                if (event->at > span.until) break;
                if (stops(*event)) return {span.from, event->at};
                if (fires(*event)) span.until = event->at + event->value + Overdue;
            }
            return span;
        }

        // What a shot hit, by the damage recorded with it.
        std::optional<CombatRecord> HitOfShot(const Streams& streams, std::uint8_t shooter, const ShotRecord& shot) {
            constexpr float SameMoment = 0.05f;
            std::optional<CombatRecord> nearest;
            for (const auto& record : Window(streams.Combat().View(), shot.at - SameMoment, shot.at + SameMoment))
                if (HitCode(record) && record.source == shooter && record.device == shot.device && (!nearest || std::abs(record.at - shot.at) < std::abs(nearest->at - shot.at))) nearest = record;
            return nearest;
        }

        // Whom a beam healed or hit around the last time it did, or around the first before that, a bit a slot.
        std::uint32_t ReachedBy(const Snapshot& s, std::uint8_t shooter, const ShotRecord& shot, float until, double acting) {
            // It heals every 0.15 seconds, and one turn's heals are recorded up to a step of the server apart.
            constexpr float HitBefore = 0.05f, Turn = 0.2f;
            const auto reached = [&](const CombatRecord& record) {
                // Heals are recorded without their device.
                const bool healed = record.code == static_cast<std::uint8_t>(EventCode::Healed);
                return (healed || (HitCode(record) && record.device == shot.device)) && record.source == shooter && record.target < StreamPlayers && record.target != shooter;
            };
            const auto records = Window(s.streams->Combat().View(), shot.at - HitBefore, until);
            std::optional<float> last;
            for (const auto& record : records) {
                if (last && record.at > acting) break;
                if (reached(record)) last = record.at;
            }
            std::uint32_t slots = 0;
            if (!last) return slots;
            for (const auto& record : Window(records, *last - Turn, *last + Turn))
                if (reached(record)) slots |= 1u << record.target;
            return slots;
        }

        const FightPose::Track* TrackOfSlot(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, int slot) {
            const auto track = tracks.find(PlayerOfSlot(s, static_cast<std::uint8_t>(slot)));
            return track != tracks.end() ? &track->second : nullptr;
        }

        // The one of those that a beam holds, at whom its shot ended. Null without one.
        const FightPose::Track* HeldOf(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const ShotRecord& shot, std::uint32_t slots) {
            const FightPose::Track* held = nullptr;
            double nearest = DBL_MAX;
            for (; slots; slots &= slots - 1) {
                const auto* track = TrackOfSlot(s, tracks, std::countr_zero(slots));
                const auto body = track ? BodyAt(*track, shot.at) : std::nullopt;
                const double away = body ? std::hypot(body->at.x - shot.x, body->at.y - shot.y, body->at.z - shot.z) : DBL_MAX;
                if (away < nearest) {
                    held = track;
                    nearest = away;
                }
            }
            return held;
        }

        // Where the beam of a firing loop ends, moved every frame as TgWeaponMeshActor.UpdateBeamEffects does. The watched
        // player's ends where their aim meets an opponent or the map (GetAccurateBeamTarget); anyone else's goes from the
        // weapon the way they are seen to face, through whoever is there, and a little raised (GetSimulatedBeamTarget).
        Position LoopEnd(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const Player& player, const ChampionAssets::ShotStyle& style, const std::optional<CombatRecord>& hit, const ShotAim& aim, const Position& start, bool watched, float clock) {
            constexpr double AimedAt = 1000, EndRaised = 25;
            const Position& along = aim.along;
            const double range = style.ballistics.range > 0 ? style.ballistics.range : AimedAt;
            const auto after = [&along](const Position& from, double reach) { return Position{from.x + along.x * reach, from.y + along.y * reach, from.z + along.z * reach}; };
            const auto clear = [&](const Position& from) {
                const auto world = ShotFlight::WorldCollision();
                const auto surface = world ? world->Trace(from, after(from, range)) : std::nullopt;
                return surface ? range * surface->fraction : range;
            };
            const bool hitPlaced = hit && (hit->x != 0 || hit->y != 0 || hit->z != 0);

            if (watched) {
                double reach = clear(aim.eyes);
                for (const auto& [id, track] : tracks) {
                    const Player* other = PlayerById(s, id);
                    if (!other || other->team == player.team || HiddenWhileFightRuns(s, fight, *other)) continue;
                    const auto body = BodyAt(track, clock);
                    if (const auto into = body ? IntoBody(aim.eyes, along, body->at, reach) : std::nullopt) reach = *into;
                }
                // A deployable or a shield in the way is known only by the shot that hit it.
                if (hitPlaced && hit->target == NoStreamPlayer) reach = (std::min)(reach, std::hypot(hit->x - aim.eyes.x, hit->y - aim.eyes.y, hit->z - aim.eyes.z));
                return after(aim.eyes, reach);
            }

            if (style.loopStaysOnHit && hit) {
                const auto target = hit->target != NoStreamPlayer ? tracks.find(PlayerOfSlot(s, hit->target)) : tracks.end();
                if (const auto body = target != tracks.end() ? BodyAt(target->second, clock) : std::nullopt) return body->at;
                if (hitPlaced) return {hit->x, hit->y, hit->z};
            }
            Position end = after(start, clear(start));
            end.z += EndRaised;
            return end;
        }

        // Bodies and eyes at the clock, the shooter's shots and events at acting (ActionsLead). `hands` are the shooter's own
        // where the picture draws them.
        void PlaceFiringLoop(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, std::span<const ShotRecord> all, double clock, double acting, double from, const Player& player, const FightPose::Track& track, bool own, const ChampionAssets::Hands* hands, bool ownWeaponHidden, Effects::Relation relation, std::uint8_t shooter,
                             const std::function<std::optional<Position>(const std::string&)>& socketNow, FightShots& result) {
            constexpr double Radians = 0.017453292519943295;
            const ShotRecord* last = LastAt(all, static_cast<float>(acting));
            if (!last || last->at < from || (own && ownWeaponHidden)) return;
            const auto read = ChampionAssets::ReadShotStyle(last->device, last->mode, LookOf(player));
            const ChampionAssets::ShotStyle& style = *read;
            const Effects::ShotEffects* effects = own && style.ownEffects ? style.ownEffects.get() : style.effects.get();
            if (!effects || (effects->Of(Effects::Role::Loop).empty() && (!own || effects->Of(Effects::Role::Screen).empty()))) return;
            const LoopSpan span = LoopAround(*s.streams, shooter, *last);
            if (acting < span.from || acting > span.until + EffectTailSeconds) return;
            const bool watched = relation == Effects::Relation::Owner;
            const auto body = ShownBodyAt(track, static_cast<float>(clock), watched);
            const auto eyes = EyesWhenFired(track, player, static_cast<float>(clock));
            if (!body || !eyes) return;
            const double yaw = body->yaw * Radians, pitch = body->pitch * Radians;
            const Position along{std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
            const ShotAim aim{*eyes, {eyes->x + along.x, eyes->y + along.y, eyes->z + along.z}, along};
            const std::string& socket = own ? style.ownSockets.loop : style.sockets.loop;
            Effects::Placement placed;
            placed.relation = relation;
            placed.seed = static_cast<std::uint32_t>(shooter) << 24 ^ std::bit_cast<std::uint32_t>(span.from) ^ 0x10000000u;
            placed.age = static_cast<float>(acting - span.from);
            placed.activeFor = span.until - span.from;
            const Position start = socketNow(socket).value_or(FromEyes(aim, GuessedStart));
            const auto hit = HitOfShot(*s.streams, shooter, *last);
            Position target;
            if (style.loopHoldsTarget) {
                const std::uint32_t reached = ReachedBy(s, shooter, *last, span.until, acting);
                const FightPose::Track* held = HeldOf(s, tracks, *last, reached);
                const auto holds = held ? BodyAt(*held, static_cast<float>(clock)) : std::nullopt;
                if (!holds) return;
                target = holds->at;
                // For the clouds and crosses the beam leaves where it ends, which live 0.4 seconds.
                constexpr float LeftBehind = 0.4f;
                placed.targetBy = WayOf(*held, static_cast<float>(clock), LeftBehind);
                // Its device's second custom value: how long after the shot it finds the others.
                constexpr float FindsAfter = 0.1f;
                const float began = last->at + FindsAfter;
                if (style.loopHealsOn && style.effects && acting >= began && acting < span.until) {
                    Carrier carrier{held, static_cast<float>(clock)};
                    const Effects::Stand from{EffectVector(target), Facing(holds->yaw, 0)};
                    const Effects::Parameter unfaded{"DistanceFade", 0};
                    auto systems = style.effects->Of(Effects::Role::Loop);
                    for (auto& each : systems)
                        each.system = Effects::WithParameters(each.system, {&unfaded, 1});
                    Effects::Request(systems, GameFiles::Priority::Urgent);
                    for (std::uint32_t slots = reached; slots; slots &= slots - 1) {
                        const int slot = std::countr_zero(slots);
                        const auto* track = TrackOfSlot(s, tracks, slot);
                        const auto body = track && track != held ? BodyAt(*track, static_cast<float>(clock)) : std::nullopt;
                        if (!body) continue;
                        const std::size_t first = result.effects.size();
                        AddEffects(systems, from, static_cast<float>(acting) - began, span.until - began, 1, placed.seed ^ static_cast<std::uint32_t>(slot + 1) * 0x9e3779b9u, relation, result.effects, &carrier);
                        for (Effects::Placement& beam : std::span(result.effects).subspan(first)) {
                            beam.target = EffectVector(body->at);
                            beam.targetBy = WayOf(*track, static_cast<float>(clock), LeftBehind);
                            beam.beamsTurn = true;
                        }
                    }
                }
            } else if (style.loopFollowsAim && !own) {
                target = {start.x + along.x, start.y + along.y, start.z + along.z};
            } else {
                target = LoopEnd(s, fight, tracks, player, style, hit, aim, start, watched, static_cast<float>(clock));
            }
            placed.at = EffectVector(start);
            placed.forward = {static_cast<float>(target.x - start.x), static_cast<float>(target.y - start.y), static_cast<float>(target.z - start.z)};
            placed.target = EffectVector(target);
            std::vector<Effects::Parameter> told;
            if (style.loopFadesWithDistance) {
                // In tenths, as each value is a system of its own.
                constexpr float FadeFrom = 800, FadeTo = 3000, FadeMost = 0.7f;
                const auto length = static_cast<float>(std::hypot(target.x - start.x, target.y - start.y, target.z - start.z));
                told.push_back({"DistanceFade", std::round(std::clamp((length - FadeFrom) / (FadeTo - FadeFrom), 0.0f, 1.0f) * FadeMost * 10) / 10});
            }
            if (style.loopTellsHits) {
                told.push_back({"beamImpact", hit ? 6.0f : 2.0f});
                told.push_back({"beamAlpha", hit ? 1.0f : 0.2f});
            }
            const auto placeLoop = [&](const std::string& on, std::vector<Effects::Placed> systems, const Effects::Placement& placement) {
                if (!told.empty()) {
                    for (auto& each : systems)
                        each.system = Effects::WithParameters(each.system, told);
                    Effects::Request(systems, GameFiles::Priority::Urgent);
                }
                if (HasSocket(hands, on))
                    std::erase_if(systems, [&](const Effects::Placed& each) {
                        const auto loaded = Effects::Read(each.system);
                        if (!loaded.system || Effects::ReachesTarget(*loaded.system)) return false;
                        result.onHands.push_back({{each, on}, placement.age, placement.activeFor, placement.seed});
                        return true;
                    });
                PlaceSystems(systems, placement, result.effects);
            };
            placeLoop(socket, effects->Of(Effects::Role::Loop), placed);
            for (const auto& row : own ? style.ownMoreRows : style.moreRows) {
                if (row.role != Effects::Role::Loop) continue;
                const Position at = socketNow(row.socket).value_or(start);
                Effects::Placement more = placed;
                more.at = EffectVector(at);
                more.forward = {static_cast<float>(target.x - at.x), static_cast<float>(target.y - at.y), static_cast<float>(target.z - at.z)};
                more.seed ^= 0x2545f491u;
                placeLoop(row.socket, row.systems, more);
            }
            // An ability's on-screen systems are its first-person model's rows, which PlaceHandAbilityEffects puts on the lens.
            if (!own || last->slot > 1) return;
            // As TgEmitter_CameraEffect: m_fDistFromCamera ahead of the eye, facing along the view.
            constexpr double DistFromCamera = 225;
            placed.at = EffectVector({eyes->x + along.x * DistFromCamera, eyes->y + along.y * DistFromCamera, eyes->z + along.z * DistFromCamera});
            placed.forward = EffectVector(along);
            PlaceEffects(effects, Effects::Role::Screen, placed, result.effects);
        }

        void PlaceGrenadeEffects(const Effects::ShotEffects* effects, const ShotFlight::Flight& flight, float ends, float since, float bounceShowsFaster, const Effects::Placement& placed, std::vector<Effects::Placement>& out) {
            if (!effects) return;
            if (!effects->Of(Effects::Role::Bounce).empty()) {
                std::optional<float> next;
                for (std::size_t leg = flight.legs.size(); leg-- > 1;) {
                    const auto& bounce = flight.legs[leg];
                    if (!bounce.bounced || std::hypot(bounce.velocity[0], bounce.velocity[1], bounce.velocity[2]) <= bounceShowsFaster) continue;
                    if (since >= bounce.start) {
                        Effects::Placement bounced = placed;
                        bounced.flightFrom = bounce.start;
                        bounced.age = since - bounce.start;
                        bounced.activeFor = next.value_or(ends) - bounce.start;
                        bounced.seed ^= static_cast<std::uint32_t>(leg) * 0x9e3779b9u;
                        PlaceEffects(effects, Effects::Role::Bounce, bounced, out);
                    }
                    next = bounce.start;
                }
            }
            if (flight.landed >= 0 && since >= flight.landed) {
                Effects::Placement fuse = placed;
                fuse.flightFrom = flight.landed;
                fuse.age = since - flight.landed;
                fuse.activeFor = ends - flight.landed;
                fuse.seed ^= 0x7f4a7c15u;
                PlaceEffects(effects, Effects::Role::Fuse, fuse, out);
            }
        }

        // The round shadow on the floor below a projectile, the smaller the higher it is (ATgProj_Simulated::TickSpecial).
        void PlaceShotShadow(const Effects::ShotEffects* effects, const Position& at, float reach, Effects::Placement placed, std::vector<Effects::Placement>& out) {
            if (!effects || effects->Of(Effects::Role::Shadow).empty()) return;
            const auto world = ShotFlight::WorldCollision();
            const auto floor = world ? world->Trace(at, {at.x, at.y, at.z - reach}) : std::nullopt;
            if (!floor) return;
            placed.flight = nullptr;
            placed.at = EffectVector({at.x, at.y, at.z - reach * floor->fraction});
            placed.forward = {0, 0, -1};
            placed.up = {1, 0, 0};
            placed.scale = 1 - static_cast<float>(floor->fraction);
            PlaceEffects(effects, Effects::Role::Shadow, placed, out);
        }

        void PlaceGroundRun(const ChampionAssets::ShotStyle& style, const Effects::ShotEffects* effects, const ShotRecord& shot, const FightPose::Track& track, float age, Effects::Placement placed, std::vector<Effects::Placement>& out) {
            constexpr double Radians = 0.017453292519943295, Above = 120, Below = 400;
            const auto& flight = style.ballistics;
            const TrackRecord* facing = FightPose::PointAt(track, shot.at);
            if (!facing || !(flight.speed > 0)) return;
            const float ends = flight.range > 0 ? flight.range / flight.speed : ShotFlight::LongestFlight;
            const double run = flight.speed * (std::min)(age, ends);
            const auto world = ShotFlight::WorldCollision();
            placed.age = age;
            placed.activeFor = ends;
            placed.scale = 1 + flight.growth * static_cast<float>(run);
            const std::uint32_t seed = placed.seed;
            for (int element = 0; element < flight.elements; ++element) {
                const double yaw = (facing->yaw + (element - (flight.elements - 1) / 2.0) * flight.fanDegrees) * Radians;
                const Position along{std::cos(yaw), std::sin(yaw), 0};
                Position at{shot.x + along.x * run, shot.y + along.y * run, shot.z};
                if (world && flight.hitsWorld)
                    if (const auto floor = world->Trace({at.x, at.y, at.z + Above}, {at.x, at.y, at.z - Below})) at.z = at.z + Above - (Above + Below) * floor->fraction;
                placed.at = EffectVector(at);
                placed.forward = EffectVector(along);
                placed.seed = seed ^ static_cast<std::uint32_t>(element) * 0x9e3779b9u;
                PlaceEffects(effects, Effects::Role::Flight, placed, out);
            }
        }

        // What a weapon shows for a shot because of an ability its shooter was using, null for its usual groups.
        const ChampionAssets::ShotStyle::Swapped* SwappedAt(const ChampionAssets::ShotStyle& style, const FightPose::Doings& doings, float at) {
            const auto found = std::find_if(style.swapped.begin(), style.swapped.end(), [&](const ChampionAssets::ShotStyle::Swapped& each) {
                const auto use = FightPose::LatestUse(doings, each.ability, at);
                return use && at < use->end;
            });
            return found != style.swapped.end() ? &*found : nullptr;
        }

        // The radius sent with a projectile of this fire mode's ID, where it isn't the mode's own, else 0.
        float ChangedRadius(int modeId, float sent) {
            constexpr float Same = 0.01f;
            const auto usual = ChampionAssets::ReadFireMode(modeId).radius;
            return usual && std::abs(sent - *usual) > Same ? sent : 0.0f;
        }

        // The look of the projectile the server spawned, where the device's script swapped the mode's own, or its thrower's
        // talent or cards the radius of its explosion. Null where neither did.
        std::shared_ptr<const ChampionAssets::ShotStyle> SwappedStyle(const ChampionAssets::ShotStyle& usual, int device, int mode, const ChampionAssets::Look& shooter, const ShotFlight::Flight& flight) {
            const float radius = ChangedRadius(usual.ballistics.mode, flight.radius);
            if (!radius && (!flight.projectile || flight.projectile == usual.projectile)) return nullptr;
            return ChampionAssets::ReadShotStyle(device, mode, shooter, flight.projectile, radius);
        }

        // When a projectile is gone, in seconds of its flight. Evie's storm sits where the map stopped it for as long as the rest
        // of its range would have taken.
        float GoneAfter(const ShotFlight::Flight& flight, const ShotFlight::Ballistics& ballistics) {
            if (!ballistics.staysAtWalls || flight.end != ShotFlight::End::World || !(ballistics.speed > 0)) return flight.ends;
            const float range = ballistics.range > 0 ? ballistics.range / ballistics.speed : ShotFlight::LongestFlight;
            return (std::max)(flight.ends, (std::min)(ShotFlight::LongestFlight, range));
        }

        // The way it goes at a moment of its flight, as a unit vector: lying still, or stuck to something that moves, the way
        // from its launch.
        Position WayInFlight(const ShotFlight::Flight& flight, float since, const Position& launch, bool stuck = false) {
            const auto velocity = stuck ? std::array<double, 3>{} : ShotFlight::StateAt(flight, since).velocity;
            Position way{velocity[0], velocity[1], velocity[2]};
            if (way.x == 0 && way.y == 0 && way.z == 0) way = {flight.stop.x - launch.x, flight.stop.y - launch.y, flight.stop.z - launch.z};
            const double length = (std::max)(std::hypot(way.x, way.y, way.z), 1e-6);
            return {way.x / length, way.y / length, way.z / length};
        }

        // Where a grenade last touched the map, which it goes off as if on: for 0.4 s after a bounce, and for good where it lies
        // (TgProj_FreeGrenade's PlayHitWallExplosionFX and PlayHitTargetFX). Null otherwise.
        const ShotFlight::Leg* LastTouched(const ShotFlight::Flight& flight, float since) {
            constexpr float RecentBounce = 0.4f;
            for (std::size_t each = flight.legs.size(); each-- > 1;) {
                const ShotFlight::Leg& leg = flight.legs[each];
                const bool lies = leg.velocity == std::array<double, 3>{};
                if (lies || (leg.bounced && since - leg.start < RecentBounce)) return &leg;
            }
            return nullptr;
        }

        // A projectile's skinned model on the clips its tree plays, facing the way it goes. Null until that is read.
        FightView::Actor* AddPosedShot(const ChampionAssets::ProjectileMesh& mesh, const Position& at, const Position& ahead, float age, ImU32 color, FightShots& result) {
            const auto model = ChampionAssets::AssemblyLook(mesh.posed);
            const auto loaded = ChampionAssets::Read(model);
            if (loaded.status == ChampionAssets::Status::Loading) result.notLoaded.push_back(model);
            if (!loaded.model) return nullptr;
            const auto& clips = *loaded.model->clips;
            const ChampionModel::Pose played = IntroThenLoop(clips, clips.Find(mesh.intro), clips.Find(mesh.loop), age);
            if (!played.count) return nullptr;

            constexpr double Degrees = 57.29577951308232;
            FightView::Actor actor{{at.x, at.y, at.z + loaded.model->Feet()}, static_cast<float>(std::atan2(ahead.y, ahead.x) * Degrees), 0, color, model, played, std::nullopt, false};
            // The mesh sits a quarter turn round in its component, so what pitches the projectile rolls the mesh.
            actor.meshRoll = static_cast<float>(-std::atan2(ahead.z, std::hypot(ahead.x, ahead.y)) * Degrees);
            actor.thrown = true;
            return &result.posed.emplace_back(std::move(actor));
        }

        // Its wick burns down and it flashes, faster in its last second and faster still in the last half
        // (ATgProj_GrumpyBomb::TickSpecial). Dark until it lands.
        std::vector<ChampionLook::Setting> GrumpyBombSettings(const ShotFlight::Flight& flight, float since) {
            const bool burns = flight.landed >= 0 && since >= flight.landed && flight.ends > flight.landed;
            const float left = flight.ends - since;
            const float burnt = burns ? 1 - left / (flight.ends - flight.landed) : 0.0f;
            const float speed = !burns ? 0.0f : left <= 0.5f ? 8.0f : left <= 1 ? 4.0f : 2.0f;
            return {{"EFlash Entire Mesh Brightness", {burnt, burnt, burnt, burnt}}, {"WickBurn", {burnt, burnt, burnt, burnt}}, {"EFlash Speed", {speed, speed, speed, speed}}};
        }

        // One projectile that shows by now.
        struct FlownShot {
            const Player& thrower; // Or whose pet threw it.
            std::uint8_t slot;     // The thrower's stream slot.
            const ChampionAssets::ShotStyle& style;
            const Effects::ShotEffects* effects;
            std::shared_ptr<const ShotFlight::Flight> flight;
            Position launch, along; // The way it was aimed, as a unit vector.
            float since, ends;      // Seconds of its flight: now, and when it is gone (GoneAfter).
            ImU32 color;
            Effects::Relation relation;
            std::uint32_t seed;
            bool withBurst; // ThrownWithBurst.
            float size = 1; // Times its own.
        };

        void PlaceFlightEffects(const FlownShot& shot, std::vector<Effects::Placement>& out) {
            const ShotFlight::Flight& flight = *shot.flight;
            Effects::Placement placed;
            placed.relation = shot.relation;
            placed.seed = shot.seed;
            placed.forward = EffectVector(shot.along);
            placed.at = EffectVector(shot.launch);
            placed.flight = shot.flight;
            placed.flightFrom = flight.shows;
            placed.age = shot.since - flight.shows;
            placed.scale = shot.size;
            placed.activeFor = (std::max)((shot.style.flightEndsOnLanding && flight.landed >= 0 ? flight.landed : shot.ends) - flight.shows, 0.0f);
            PlaceEffects(shot.effects, Effects::Role::Flight, placed, out);
            if (shot.style.chargedFrom > 0 && shot.withBurst) PlaceEffects(shot.effects, Effects::Role::Charged, placed, out);
            if (shot.since >= shot.ends) return;
            PlaceGrenadeEffects(shot.effects, flight, shot.ends, shot.since, shot.style.bounceEffectSpeed, placed, out);
            PlaceShotShadow(shot.effects, ShotFlight::StateAt(flight, shot.since).at, shot.style.shadowReach, placed, out);
        }

        // Dredge's shell only from where it lies until it goes off (TgProj_DredgeRMB's TimerExplode).
        void AddThreat(const FlownShot& shot, std::vector<Threat>& out) {
            const ChampionAssets::ShotStyle& style = shot.style;
            const float from = style.flightEndsOnLanding ? shot.flight->landed : shot.flight->shows;
            if (!style.warningIcon || shot.relation != Effects::Relation::Enemy || from < 0 || shot.since < from) return;
            out.push_back({ShotFlight::StateAt(*shot.flight, shot.since).at, style.warningIcon, style.ballistics.radius});
        }

        // Only a projectile with a model of its own shows one; the rest are their flight effects alone.
        void AddFlying(const FlownShot& shot, const Outlines& outlines, FightShots& result) {
            // A model faces the way it went over this much of its flight.
            constexpr double TrailSeconds = 0.03;
            AddThreat(shot, result.threats);
            const ChampionAssets::ShotStyle& style = shot.style;
            const ShotFlight::Flight& flight = *shot.flight;
            const auto mesh = ChampionAssets::ReadProjectile(style.projectile, style.projectileAssembly);
            if (!mesh || !mesh->ownMesh) return;
            const auto head = ShotFlight::StateAt(flight, shot.since);
            const bool stuck = (style.ballistics.becomes || style.ballistics.sticksFor > 0) && flight.landed >= 0 && shot.since >= flight.landed;
            const bool still = head.velocity == std::array<double, 3>{};
            // Lying still or stuck to someone, it keeps facing the way it came in.
            const float flew = stuck ? flight.landed : still ? flight.legs.back().start : shot.since;
            const auto tail = ShotFlight::StateAt(flight, (std::max)(0.0f, flew - static_cast<float>(TrailSeconds)));
            const auto nose = ShotFlight::StateAt(flight, flew);
            Position ahead{nose.at.x - tail.at.x, nose.at.y - tail.at.y, nose.at.z - tail.at.z};
            // One that rolled out goes nowhere, and so faces the world's X (ATgProjectile::TickSpecial).
            if (still && style.grenade) ahead = {1, 0, 0};
            if (style.grumpyBomb) ahead.z = 0;
            const auto outline = style.outlined ? outlines.OfShot(shot.thrower.id, shot.thrower.team, head.at) : std::nullopt;
            if (auto* const posed = mesh->posed ? AddPosedShot(*mesh, head.at, ahead, shot.since - flight.shows, shot.color, result) : nullptr) {
                if (style.grumpyBomb) posed->settings.body = GrumpyBombSettings(flight, shot.since);
                posed->outline = outline;
                return;
            }
            result.shapes.push_back({{head.at.x - ahead.x, head.at.y - ahead.y, head.at.z - ahead.z}, head.at, shot.color, style.projectile, 0, flew, style.projectileAssembly, outline});
        }

        // As the game's projectile where it ends: a player hit shows its hit effect alone, facing along the flight; a surface its
        // wall effect and a run-out its fizzle, facing back; one that goes off at its range its in-air burst, facing the
        // world's X. One that stuck there faces along the flight whatever it hit. A hit on an unseen opponent shows nothing,
        // save an explosion's (TgProjectile.SuppressHitTargetFX).
        void PlaceStop(const Snapshot& s, const FlownShot& shot, double clock, const UnseenAt& unseenAt, std::vector<Effects::Placement>& out) {
            const ChampionAssets::ShotStyle& style = shot.style;
            const ShotFlight::Flight& flight = *shot.flight;
            if (flight.end == ShotFlight::End::Placed) return; // TakePieces shows it from there on.
            const bool blastless = LosesBlast(s, shot.slot, style);
            const Effects::ShotEffects* const effects = blastless ? style.blastlessEffects.get() : shot.effects;
            const bool goesOff = flight.end != ShotFlight::End::Range || (style.ballistics.explodesAtRange && !blastless);
            const bool sticks = style.ballistics.sticksFor > 0;
            const Effects::Vec3 ahead = EffectVector(WayInFlight(flight, shot.ends, shot.launch, sticks));
            const auto shows = [effects](Effects::Role role) { return effects && !effects->Of(role).empty(); };
            Effects::Placement stopped;
            stopped.relation = shot.relation;
            stopped.seed = shot.seed ^ 0x51ed270bu;
            stopped.at = EffectVector(flight.stop);
            stopped.forward = {-ahead.x, -ahead.y, -ahead.z};
            stopped.age = shot.since - shot.ends;
            // A grenade that hits a player just after a bounce shows its wall effect.
            const bool justBounced = style.grenade && LastTouched(flight, shot.ends);
            if (flight.detonated && shows(Effects::Role::Detonated)) {
                stopped.forward = style.ballistics.setOffBySlot ? Effects::Vec3{flight.normal[0], flight.normal[1], flight.normal[2]} : ahead;
                PlaceEffects(effects, Effects::Role::Detonated, stopped, out);
                return;
            }
            Effects::Role role = Effects::Role::Impact;
            if (flight.end == ShotFlight::End::Player && !justBounced) {
                if ((blastless || style.ballistics.radius <= 0) && flight.struck < StreamPlayers && unseenAt(s.streams->PlayerIds()[flight.struck], flight.stop, clock - stopped.age)) return;
                role = Effects::Role::Hit;
                stopped.forward = ahead;
            } else if (flight.end == ShotFlight::End::Range) {
                role = goesOff ? Effects::Role::InAir : Effects::Role::Fizzle;
                if (goesOff) stopped.forward = style.ballistics.burstAlongFlight ? ahead : Effects::Vec3{1, 0, 0};
            }
            if (sticks) stopped.forward = ahead;
            if (role != Effects::Role::Fizzle && shot.withBurst && shows(Effects::Role::TalentBurst)) role = Effects::Role::TalentBurst;
            PlaceEffects(effects, role, stopped, out);
            if (role == Effects::Role::Hit || role == Effects::Role::Impact) {
                stopped.forward = ahead;
                PlaceEffects(effects, Effects::Role::Extra, stopped, out);
            }
            if (goesOff && shows(Effects::Role::Blast) && TookTalent(s, shot.thrower, shot.slot, &ChampionAssets::AbilityEffects::blastTalent)) {
                stopped.forward = {flight.normal[0], flight.normal[1], flight.normal[2]};
                PlaceEffects(effects, Effects::Role::Blast, stopped, out);
            }
        }

        // A projectile the server spawned that the recording has no shot of: one thrown by a pet, by another projectile as it
        // went off, or by a device that fires on its own.
        struct ServerShot {
            float at = 0;
            std::size_t index = 0;  // Among Streams::Projectiles().
            std::uint8_t owner = 0; // Stream slot.
            ChampionAssets::FireMode mode;
            int projectile = 0;
        };

        // Whose projectile the recording has no shot of this is, by stream slot. Null for one a player's recorded shot threw.
        std::optional<std::uint8_t> OwnerWithoutShot(const Streams& streams, std::size_t index, const ChampionAssets::FireMode& mode) {
            constexpr std::uint8_t Exploded = 1;
            constexpr float ShotWithin = 0.25f;
            constexpr double SamePlace = 1;
            const auto ring = streams.Projectiles().View();
            const ProjectileRecord& spawn = ring[index];
            if (spawn.player >= StreamPlayers) {
                const auto pieces = PieceFrameAt(streams.Pieces().View(), spawn.at);
                const auto pet = std::ranges::find_if(pieces, [&spawn](const PieceRecord& piece) { return piece.kind == static_cast<std::uint8_t>(PieceKind::Pet) && piece.id == spawn.actor; });
                return pet != pieces.end() && pet->owner < StreamPlayers ? std::optional(pet->owner) : std::nullopt;
            }
            // One of a mode that their shots have too is one of those, read late.
            const auto shots = streams.Of(spawn.player).shots.View();
            const auto fires = [&mode](const ShotRecord& shot) { return shot.device == mode.device; };
            if (std::ranges::none_of(Window(shots, spawn.at - ShotWithin, spawn.at + ShotWithin), fires) && std::ranges::none_of(shots, [&](const ShotRecord& shot) { return fires(shot) && shot.mode == mode.mode; })) return spawn.player;
            // What it split off went off right before it, in the same read.
            for (std::size_t each = index; each-- > 0 && ring[each].at == spawn.at;)
                if (ring[each].type == Exploded && std::hypot(ring[each].x - spawn.x, ring[each].y - spawn.y, ring[each].z - spawn.z) < SamePlace) return spawn.player;
            return std::nullopt;
        }

        struct ServerShots {
            std::shared_ptr<const std::vector<ServerShot>> all;
            float until = FLT_MAX; // From here on they aren't found yet.
        };

        // All of them so far, found once for a recording.
        ServerShots ServerShotsOf(const Snapshot& s) {
            // The shots about a spawn are read first.
            constexpr float ReadAfter = 0.5f;
            struct Known {
                std::weak_ptr<const Streams> streams;
                std::uint64_t session = 0;
                std::size_t looked = 0;
                std::shared_ptr<const std::vector<ServerShot>> shots = std::make_shared<std::vector<ServerShot>>();
            };

            static std::mutex mutex;
            static Known known;
            std::scoped_lock lock(mutex);
            if (known.streams.lock() != s.streams || known.session != s.session) known = {s.streams, s.session};
            const auto ring = s.streams->Projectiles().View();
            const float until = s.active || s.following ? static_cast<float>(s.seconds) - ReadAfter : FLT_MAX;
            // One whose fire mode is still being read holds back those after it, whose modes are asked for meanwhile.
            bool waits = false;
            std::vector<ServerShot> found;
            for (std::size_t i = known.looked; i < ring.size() && ring[i].at <= until; ++i) {
                const ProjectileRecord& spawn = ring[i];
                if (spawn.type == 0) {
                    const auto ids = static_cast<std::uint32_t>(spawn.fireMode); // The projectile's row above the fire mode's.
                    const auto mode = ChampionAssets::ReadFireMode(static_cast<int>(ids & 0xffff));
                    waits |= !mode.known;
                    const auto owner = !waits && mode.device ? OwnerWithoutShot(*s.streams, i, mode) : std::nullopt;
                    if (owner) found.push_back({spawn.at, i, *owner, mode, static_cast<int>(ids >> 16)});
                }
                if (!waits) known.looked = i + 1;
            }
            if (!found.empty()) {
                found.insert(found.begin(), known.shots->begin(), known.shots->end());
                known.shots = std::make_shared<std::vector<ServerShot>>(std::move(found));
            }
            return {known.shots, known.looked < ring.size() ? ring[known.looked].at : FLT_MAX};
        }

        std::shared_ptr<const ChampionAssets::ShotStyle> StyleOf(const ServerShot& shot, const Player& owner) {
            return ChampionAssets::ReadShotStyle(shot.mode.device, shot.mode.mode, LookOf(owner), shot.projectile);
        }

        // The shots of one player.
        FightShots ShotsAt(const Snapshot& s, const Fight& fight, double clock, const std::map<int, FightPose::Track>& tracks, int id, const FightPose::Track& track, int viewersTeam, int watching, int ownEyes, const ChampionAssets::Hands* ownHands, bool ownWeaponHidden, const OwnSocketAt& ownSocketAt, const UnseenAt& unseenAt, const Outlines& outlines) {
            FightShots result;
            const auto [from, to] = FightWindow(fight);
            const auto ids = s.streams->PlayerIds();
            std::array<int, StreamPlayers> teams;
            teams.fill(-1);
            for (std::size_t slot = 0; slot < ids.size(); ++slot)
                if (const Player* each = PlayerById(s, ids[slot])) teams[slot] = each->team;
            const float recordedUntil = s.active || s.following ? static_cast<float>(s.seconds) : FLT_MAX;
            const Player* player = PlayerById(s, id);
            const auto slot = std::find(ids.begin(), ids.end(), id);
            if (!player || slot == ids.end() || HiddenWhileFightRuns(s, fight, *player)) return result;
            const auto shooter = static_cast<std::uint8_t>(slot - ids.begin());
            const auto all = s.streams->Of(shooter).shots.View();
            // Their shots at acting; a shot's sockets at the picture's moment their hands or body fired it.
            const double usualLead = ActionsLead(s, id), acting = clock + usualLead;
            const OwnDoings* const pressed = OwnDoingsOf(s, id);
            const ImU32 color = ViewTeamColor(s, *player, viewersTeam);
            const Effects::Relation relation = RelationTo(*player, watching, viewersTeam);
            const bool own = id == ownEyes;
            const ChampionAssets::Hands* const hands = own ? ownHands : nullptr;
            const auto shooterLook = LookOf(*player);
            const auto socketAt = [&](const std::string& socket, double moment, bool keep, bool behindEyes = false) -> std::optional<Position> {
                if (socket.empty()) return std::nullopt;
                return own ? ownSocketAt(socket, moment, keep, behindEyes) : BodySocketAt(s, *player, track, socket, moment, keep);
            };
            // Posed once for every flash of theirs in this picture.
            std::map<std::string, std::optional<Position>> socketsNow;
            const auto socketNow = [&](const std::string& socket) {
                const auto known = socketsNow.find(socket);
                return known != socketsNow.end() ? known->second : socketsNow.emplace(socket, socketAt(socket, clock, false)).first->second;
            };
            // Each shot is looked up against the hits around it, every frame. No weapon fires this many in the
            // time one stays in the picture; a stranger's recording can say one did.
            constexpr std::size_t MostShotsShown = 512;
            const double upTo = pressed ? acting + LongestAnswer : acting;
            auto recent = Window(all, static_cast<float>((std::max)(from, acting - ShotFlight::LongestFlight - EffectTailSeconds)), static_cast<float>((std::min)(to, upTo)));
            recent = recent.last((std::min)(recent.size(), MostShotsShown));
            // Shots a pawn they possessed fired are that pawn's to show, not their weapon's: the stretches on one
            // that the oldest and the newest of these fall in.
            std::array<std::pair<float, float>, 2> onPawn{};
            if (!recent.empty()) {
                std::size_t found = 0;
                for (const float at : {recent.front().at, recent.back().at})
                    if (const auto possessed = PossessedAt(*player, track, at)) onPawn[found++] = {track.points[possessed->span.first].at, possessed->span.until};
            }

            const auto byPawn = [&onPawn](float at) { return (at >= onPawn[0].first && at < onPawn[0].second) || (at >= onPawn[1].first && at < onPawn[1].second); };
            if (recent.empty() || !byPawn(recent.back().at)) PlaceFiringLoop(s, fight, tracks, all, clock, acting, from, *player, track, own, hands, ownWeaponHidden, relation, shooter, socketNow, result);
            std::optional<FightPose::Doings> doings;
            const auto swappedAt = [&](const ChampionAssets::ShotStyle& style, float at) -> const ChampionAssets::ShotStyle::Swapped* {
                if (style.swapped.empty()) return nullptr;
                if (!doings) doings = DoingsOf(s, id);
                return SwappedAt(style, *doings, at);
            };
            for (const auto& shot : recent) {
                if (byPawn(shot.at)) continue;
                const auto index = static_cast<std::size_t>(&shot - all.data());
                const double lead = LeadOfShot(pressed, all, index, usualLead), firedAt = shot.at - lead;
                const auto age = static_cast<float>(clock - firedAt);
                if (age < 0) continue;
                const auto read = ChampionAssets::ReadShotStyle(shot.device, shot.mode, shooterLook);
                const ChampionAssets::ShotStyle& style = *read;
                // Nothing an instant shot leaves behind lasts as long as the longest flight does.
                constexpr float InstantShows = 7.5f;
                if (style.kind == ChampionAssets::ShotKind::Line && age > InstantShows) continue;
                const Effects::ShotEffects* effects = own && style.ownEffects ? style.ownEffects.get() : style.effects.get();
                std::span<const ChampionAssets::SocketRow> moreRows = own ? style.ownMoreRows : style.moreRows;
                if (const auto* swapped = swappedAt(style, static_cast<float>(firedAt + usualLead))) {
                    effects = own && swapped->ownEffects ? swapped->ownEffects.get() : swapped->effects.get();
                    moreRows = own ? swapped->ownMoreRows : swapped->moreRows;
                }
                const ChampionAssets::ShotSockets& sockets = own ? style.ownSockets : style.sockets;
                const bool flashShows = !(own && ownWeaponHidden) && RoleShows(effects, Effects::Role::Muzzle, age);
                Effects::Placement placed;
                placed.relation = relation;
                placed.seed = static_cast<std::uint32_t>(shooter) << 24 ^ static_cast<std::uint32_t>(index);
                const bool traced = effects && std::any_of(effects->Of(Effects::Role::Tracer).begin(), effects->Of(Effects::Role::Tracer).end(), [](const Effects::Placed& each) { return Effects::Read(each.system).system != nullptr; });
                // A support device's instant fire, as Lian's Grace shot: the game draws the weapon's tracer to each
                // player it hit.
                if (style.kind == ChampionAssets::ShotKind::Line && SupportEquip(shot.slot)) {
                    if (!traced || !RoleShows(effects, Effects::Role::Tracer, age)) continue;
                    const auto aim = AimOfShot(track, *player, shot, false, lead);
                    if (!aim) continue;
                    const Position start = socketAt(sockets.tracer, firedAt, true).value_or(FromEyes(*aim, GuessedStart));
                    constexpr float HitsBefore = 0.05f, HitsAfter = 0.3f;
                    std::uint32_t each = 0;
                    for (const auto& hit : Window(s.streams->Combat().View(), shot.at - HitsBefore, shot.at + HitsAfter)) {
                        if (hit.code != static_cast<std::uint8_t>(EventCode::Hit) || hit.source != shooter || hit.device != shot.device || (hit.x == 0 && hit.y == 0 && hit.z == 0)) continue;
                        placed.age = age;
                        placed.seed ^= ++each * 0x9e3779b9u;
                        placed.at = EffectVector(start);
                        placed.forward = {static_cast<float>(hit.x - start.x), static_cast<float>(hit.y - start.y), static_cast<float>(hit.z - start.z)};
                        placed.target = EffectVector(Position{hit.x, hit.y, hit.z});
                        PlaceEffects(effects, Effects::Role::Tracer, placed, result.effects);
                        placed.target = {};
                    }
                    continue;
                }
                if (style.kind == ChampionAssets::ShotKind::Line && style.tracerFromHealed) {
                    placed.age = age;
                    if (traced) PlaceHealingArrows(s, tracks, *player, track, shot, style, effects, socketAt(sockets.tracer, firedAt, true), placed, result.effects);
                    continue;
                }
                // An ability's instant shot shows only where the game gives it a beam, as Lian's Presence; its flash is
                // the ability's own effect.
                if (style.kind == ChampionAssets::ShotKind::Line && (PrimaryShot(shot) || traced)) {
                    const auto aim = AimOfShot(track, *player, shot, false, lead);
                    if (!aim) continue;
                    const Effects::Vec3 along = EffectVector(aim->along);
                    placed.age = age;
                    const float tracerSpeed = effects == style.effects.get() ? style.tracerSpeed : effects == style.ownEffects.get() ? style.ownTracerSpeed : 0;
                    const bool muzzleShows = flashShows && PrimaryShot(shot);
                    // As TgDeviceForm.FireMultiUnpacked: each pellet's tracer and what it hit, the ones behind the muzzle left
                    // out (PlayImpactEffects), and one muzzle flash for the shot.
                    if (const auto volley = style.pellets > 1 ? VolleyAt(s, fight, tracks, shooter, shot, index, *aim, style) : nullptr) {
                        const bool tracerShows = RoleShows(effects, Effects::Role::Tracer, age);
                        const std::string& tracerSocket = style.turnSockets.empty() ? sockets.tracer : style.turnSockets[index % style.turnSockets.size()];
                        const Position guessed = FromEyes(*aim, GuessedStart);
                        const Position start = socketAt(tracerSocket, firedAt, true).value_or(guessed);
                        const std::uint32_t seed = placed.seed;
                        for (std::size_t pellet = 0; pellet < volley->pellets.size(); ++pellet) {
                            const auto& each = volley->pellets[pellet];
                            const Position toEnd{each.end.x - start.x, each.end.y - start.y, each.end.z - start.z};
                            if (toEnd.x * aim->along.x + toEnd.y * aim->along.y + toEnd.z * aim->along.z <= 0) continue;
                            placed.seed = seed ^ static_cast<std::uint32_t>(pellet + 1) * 0x9e3779b9u;
                            if (tracerShows) PlaceTracer(effects, placed, start, each.end, tracerSpeed, result.effects);
                            placed.at = EffectVector(each.end);
                            placed.forward = each.facing;
                            PlaceEffects(effects, each.role, placed, result.effects);
                        }
                        if (muzzleShows) {
                            placed.seed = seed;
                            placed.forward = along;
                            PlaceMuzzle(*effects, moreRows, style, own, hands, index, placed, guessed, socketNow, result);
                        }
                        continue;
                    }
                    // A weapon that fires from each hand in turn says nothing of which hand a shot left, so they take
                    // turns by the shot's place in the recording.
                    const auto& turn = style.turnSockets;
                    const std::size_t starts = turn.empty() || !style.bothAtOnce ? 1 : turn.size();
                    const bool hitShows = PastMuzzle(*aim, aim->end, [&](const std::string& socket) { return socketAt(socket, firedAt - BeforeKick, true); });
                    const bool tracerShows = hitShows && RoleShows(effects, Effects::Role::Tracer, age);
                    for (std::size_t each = 0; each < starts && (muzzleShows || tracerShows); ++each) {
                        const std::string& tracerSocket = turn.empty() ? sockets.tracer : turn[(index + each) % turn.size()];
                        const Position guessed = FromEyes(*aim, GuessedStart);
                        placed.seed ^= static_cast<std::uint32_t>(each) * 0x9e3779b9u;
                        if (tracerShows) PlaceTracer(effects, placed, socketAt(tracerSocket, firedAt, true).value_or(guessed), aim->end, tracerSpeed, result.effects);
                        if (muzzleShows) {
                            placed.forward = along;
                            PlaceMuzzle(*effects, moreRows, style, own, hands, index + each, placed, guessed, socketNow, result);
                        }
                    }
                    if (!hitShows) continue;
                    // As the game's PlayInstantHitImpactEffects: a player hit shows the weapon's hit effect alone, which
                    // pawns never swap.
                    placed.at = EffectVector(aim->end);
                    placed.forward = {-along.x, -along.y, -along.z};
                    if (InstantShotHit(*s.streams, shooter, shot, aim->end)) {
                        PlaceEffects(effects, Effects::Role::Hit, placed, result.effects);
                    } else if (const auto surface = SurfaceAt(*aim, style.ballistics.range)) {
                        placed.forward = *surface;
                        PlaceEffects(effects, Effects::Role::Impact, placed, result.effects);
                    } else {
                        PlaceEffects(effects, Effects::Role::Fizzle, placed, result.effects);
                    }
                    continue;
                }
                if (style.kind != ChampionAssets::ShotKind::Flying || (shot.flags & ShotRepeat) || RecordedTwice(all, index)) continue;
                if (style.ballistics.hugsGround) {
                    PlaceGroundRun(style, effects, shot, track, age, placed, result.effects);
                    continue;
                }
                const auto aim = AimOfShot(track, *player, shot, true, lead);
                if (!aim) continue;
                const auto& offset = (index & 1) && style.otherLaunch ? style.otherLaunch : style.launch;
                const Position launch = FromEyes(*aim, offset.value_or(GuessedStart));
                const std::uint32_t seed = placed.seed;
                for (int each = 0; each < style.burst.count; ++each) {
                    const float since = age - static_cast<float>(each) * style.burst.secondsApart;
                    if (since < 0) break;
                    const ShotAim thrown = BurstAim(*aim, each, style.burst);
                    ShotFlight::Shot asked{s.streams, shooter, index, launch, thrown.end, style.ballistics, teams, recordedUntil, each, style.burst, static_cast<float>(lead), player->local, own && player->local};
                    const auto flight = ShotFlight::Find(asked);
                    if (!flight) continue;
                    const auto swapped = SwappedStyle(style, shot.device, shot.mode, shooterLook, *flight);
                    const ChampionAssets::ShotStyle& flown = swapped && swapped->kind == ChampionAssets::ShotKind::Flying ? *swapped : style;
                    const Effects::ShotEffects* flownEffects = &flown == &style ? effects : own && flown.ownEffects ? flown.ownEffects.get() : flown.effects.get();
                    const float ends = GoneAfter(*flight, flown.ballistics);
                    placed.seed = seed ^ static_cast<std::uint32_t>(each) * 0x9e3779b9u;
                    placed.age = since;
                    // A burst flashes its fire with its first shot only.
                    if (flashShows && each == 0) {
                        placed.forward = EffectVector(aim->along);
                        PlaceMuzzle(*effects, moreRows, style, own, hands, index, placed, launch, socketNow, result);
                    }
                    if (since < flight->shows) continue;
                    // A support device's fire shows only through its flight effects.
                    if (SupportEquip(shot.slot) && (!flownEffects || flownEffects->Of(Effects::Role::Flight).empty())) continue;
                    float size = 1;
                    if (flown.growsTo > 1) {
                        if (!doings) doings = DoingsOf(s, id);
                        size = std::lerp(1.0f, flown.growsTo, FightPose::LastCharge(*doings, shot.slot, flown.chargeSeconds, shot.at).value_or(0.0f));
                    }
                    const FlownShot flying{*player, shooter, flown, flownEffects, flight, launch, thrown.along, since, ends, color, relation, placed.seed, ThrownWithBurst(s, *player, shooter, flown, shot.at), size};
                    PlaceFlightEffects(flying, result.effects);
                    // The chain's own head is what flies; its other end stays in the hand, also where Makoa's first-person
                    // pull swings that hand back past the eyes.
                    if (style.chain) {
                        if (const auto tether = TetherAt(s, fight, tracks, track, shooter, shot, launch, socketAt(style.chainSocket, clock, false, true), *flight, static_cast<float>(acting))) result.shapes.push_back({tether->first, tether->second, color, 0, style.chain});
                    } else if (since < ends) {
                        AddFlying(flying, outlines, result);
                    } else {
                        PlaceStop(s, flying, clock, unseenAt, result.effects);
                    }
                }
            }
            return result;
        }

        // Those of anyone that the recording has no shot of.
        FightShots ServerShotsAt(const Snapshot& s, const Fight& fight, double clock, int viewersTeam, int watching, const UnseenAt& unseenAt, const Outlines& outlines) {
            FightShots result;
            const auto [from, to] = FightWindow(fight);
            const auto ids = s.streams->PlayerIds();
            const float recordedUntil = s.active || s.following ? static_cast<float>(s.seconds) : FLT_MAX;
            const auto spawned = ServerShotsOf(s).all;
            for (const ServerShot& shot : Window(std::span(*spawned), static_cast<float>((std::max)(from, clock - ShotFlight::LongestFlight - EffectTailSeconds)), static_cast<float>((std::min)(to, clock)))) {
                const Player* owner = PlayerById(s, ids[shot.owner]);
                if (!owner || HiddenWhileFightRuns(s, fight, *owner)) continue;
                auto style = StyleOf(shot, *owner);
                if (style->kind != ChampionAssets::ShotKind::Flying || style->ballistics.hugsGround) continue;
                const auto flight = ShotFlight::Find({.streams = s.streams, .index = shot.index, .ballistics = style->ballistics, .recordedUntil = recordedUntil});
                if (!flight) continue;
                if (auto swapped = SwappedStyle(*style, shot.mode.device, shot.mode.mode, LookOf(*owner), *flight); swapped && swapped->kind == ChampionAssets::ShotKind::Flying) style = std::move(swapped);
                const float since = static_cast<float>(clock) - shot.at, ends = GoneAfter(*flight, style->ballistics);
                const Position& launch = flight->legs.front().from;
                const FlownShot flying{*owner, shot.owner, *style, style->effects.get(), flight, launch, WayInFlight(*flight, 0, launch), since, ends, ViewTeamColor(s, *owner, viewersTeam), RelationTo(*owner, watching, viewersTeam), static_cast<std::uint32_t>(shot.index) * 2654435761u, ThrownWithBurst(s, *owner, shot.owner, *style, shot.at)};
                PlaceFlightEffects(flying, result.effects);
                if (since < ends) {
                    AddFlying(flying, outlines, result);
                } else {
                    PlaceStop(s, flying, clock, unseenAt, result.effects);
                }
            }
            return result;
        }

        // Follows a player's shots to where they stop on the map, by the same rules as ShotsAt.
        struct MapHitFinder {
            const Snapshot& s;
            const Fight& fight;
            const std::map<int, FightPose::Track>& tracks;
            const Player& player;
            const FightPose::Track& track;
            std::uint8_t shooter = 0;
            double lead = 0;
            ChampionAssets::Look look;
            std::array<int, StreamPlayers> teams{};
            MapHits found;

            static bool LeavesMarks(const std::shared_ptr<const Effects::ShotEffects>& effects) {
                return effects && !effects->marks.empty();
            }

            void Add(MapHit hit, const std::optional<MapSurface>& surface, const Position& way, const Position& eyes) {
                if (!surface) return;
                hit.where = surface->at;
                hit.normal = surface->normal;
                hit.way = EffectVector(way);
                hit.distance = static_cast<float>(std::hypot(hit.where.x - eyes.x, hit.where.y - eyes.y, hit.where.z - eyes.z));
                found.hits.push_back(std::move(hit));
            }

            void Instant(const ShotRecord& shot, std::size_t index, const ChampionAssets::ShotStyle& style) {
                // Neither shows more than its tracer.
                if (SupportEquip(shot.slot) || style.tracerFromHealed) return;
                MapHit hit{shot.at - lead};
                hit.effects = style.effects;
                hit.ownEffects = style.ownEffects;
                if (const auto* swapped = style.swapped.empty() ? nullptr : SwappedAt(style, DoingsOf(s, player.id), shot.at)) {
                    hit.effects = swapped->effects;
                    hit.ownEffects = swapped->ownEffects;
                }
                if (!hit.ownEffects) hit.ownEffects = hit.effects;
                if (!LeavesMarks(hit.effects) && !LeavesMarks(hit.ownEffects)) return;
                const auto aim = AimOfShot(track, player, shot, false, lead);
                if (!aim) return;

                // By the weapon others see, for the shooter too, as hands are read only for whoever is watched.
                const auto muzzleAt = [&](const std::string& socket) {
                    if (ChampionAssets::Read(look).status == ChampionAssets::Status::Loading) {
                        ChampionAssets::Request(std::span(&look, 1));
                        found.known = false;
                    }
                    return BodySocketAt(s, player, track, socket, shot.at - lead - BeforeKick, true);
                };
                const auto pastMuzzle = [&](const Position& end) { return PastMuzzle(*aim, end, muzzleAt); };
                const std::uint32_t seed = static_cast<std::uint32_t>(shooter) << 24 ^ static_cast<std::uint32_t>(index);
                const auto volley = style.pellets > 1 ? VolleyAt(s, fight, tracks, shooter, shot, index, *aim, style) : nullptr;
                if (!volley) {
                    if (RanOut(*aim, style.ballistics.range) || InstantShotHit(*s.streams, shooter, shot, aim->end) || !pastMuzzle(aim->end)) return;
                    hit.seed = seed;
                    return Add(std::move(hit), SurfaceNear(aim->end, aim->along), aim->along, aim->eyes);
                }
                for (std::size_t each = 0; each < volley->pellets.size(); ++each) {
                    const PelletEnd& pellet = volley->pellets[each];
                    if (pellet.role != Effects::Role::Impact || !pastMuzzle(pellet.end)) continue;
                    const Position toEnd{pellet.end.x - aim->eyes.x, pellet.end.y - aim->eyes.y, pellet.end.z - aim->eyes.z};
                    const double length = (std::max)(std::hypot(toEnd.x, toEnd.y, toEnd.z), 1e-6);
                    const Position way{toEnd.x / length, toEnd.y / length, toEnd.z / length};
                    hit.seed = seed ^ static_cast<std::uint32_t>(each + 1) * 0x9e3779b9u;
                    Add(hit, SurfaceNear(pellet.end, way), way, aim->eyes);
                }
            }

            void Flying(const ShotRecord& shot, std::size_t index, const ChampionAssets::ShotStyle& style) {
                if (style.ballistics.hugsGround || style.chain) return;
                const auto aim = AimOfShot(track, player, shot, true, lead);
                if (!aim) return;
                const auto& offset = (index & 1) && style.otherLaunch ? style.otherLaunch : style.launch;
                const Position launch = FromEyes(*aim, offset.value_or(GuessedStart));
                const float recordedUntil = s.active || s.following ? static_cast<float>(s.seconds) : FLT_MAX;
                for (int each = 0; each < style.burst.count; ++each) {
                    const auto flight = ShotFlight::Find({s.streams, shooter, index, launch, BurstAim(*aim, each, style.burst).end, style.ballistics, teams, recordedUntil, each, style.burst, static_cast<float>(lead), player.local});
                    const auto swapped = flight ? SwappedStyle(style, shot.device, shot.mode, look, *flight) : nullptr;
                    if (!flight || (swapped && swapped->kind == ChampionAssets::ShotKind::Unknown)) {
                        found.known = false;
                        continue;
                    }
                    const ChampionAssets::ShotStyle& flown = swapped && swapped->kind == ChampionAssets::ShotKind::Flying ? *swapped : style;
                    if (SupportEquip(shot.slot) && flown.effects && flown.effects->Of(Effects::Role::Flight).empty()) continue;
                    MapHit hit{shot.at - lead + static_cast<double>(each) * style.burst.secondsApart};
                    hit.seed = static_cast<std::uint32_t>(shooter) << 24 ^ static_cast<std::uint32_t>(index) ^ static_cast<std::uint32_t>(each) * 0x9e3779b9u;
                    Stopped(std::move(hit), *flight, flown, launch, aim->eyes);
                }
            }

            // One of the player's that the recording has no shot of.
            void Spawned(const ServerShot& shot) {
                const auto style = StyleOf(shot, player);
                const float recordedUntil = s.active || s.following ? static_cast<float>(s.seconds) : FLT_MAX;
                const auto flight = style->kind == ChampionAssets::ShotKind::Flying ? ShotFlight::Find({.streams = s.streams, .index = shot.index, .ballistics = style->ballistics, .recordedUntil = recordedUntil}) : nullptr;
                if (!flight) {
                    if (style->kind != ChampionAssets::ShotKind::None) found.known = false;
                    return;
                }
                MapHit hit{shot.at};
                hit.seed = static_cast<std::uint32_t>(shot.index) * 2654435761u;
                const Position& launch = flight->legs.front().from;
                Stopped(std::move(hit), *flight, *style, launch, launch);
            }

            // `hit` is at the moment the projectile was fired.
            void Stopped(MapHit hit, const ShotFlight::Flight& flight, const ChampionAssets::ShotStyle& flown, const Position& launch, const Position& eyes) {
                const auto& effects = LosesBlast(s, shooter, flown) ? flown.blastlessEffects : flown.effects;
                if (!LeavesMarks(effects) || flight.end == ShotFlight::End::Range || flight.end == ShotFlight::End::Placed) return;
                const bool setOff = flight.detonated && flown.ballistics.setOffBySlot;
                if (flight.detonated && !setOff && !effects->Of(Effects::Role::Detonated).empty()) return;

                const float gone = GoneAfter(flight, flown.ballistics);
                const ShotFlight::Leg* const touched = flown.grenade ? LastTouched(flight, gone) : nullptr;
                if (!touched && flight.end != ShotFlight::End::World) return;
                constexpr float JustBefore = 0.001f;
                const Position way = WayInFlight(flight, touched ? touched->start - JustBefore : gone, launch);
                auto surface = SurfaceNear(touched ? touched->from : flight.stop, way);
                if (surface && touched) surface->at = flight.stop;

                const auto firedAt = static_cast<float>(hit.at + lead);
                hit.at += gone;
                hit.effects = hit.ownEffects = effects;
                if (setOff) hit.role = Effects::Role::Detonated;
                if (!effects->Of(Effects::Role::TalentBurst).empty()) {
                    if (!ChampionAssets::ReadAbilityEffects(look)) found.known = false;
                    if (ThrownWithBurst(s, player, shooter, flown, firedAt)) hit.role = Effects::Role::TalentBurst;
                }
                Add(std::move(hit), surface, way, eyes);
            }
        };

    } // namespace

    MapHits MapHitsOf(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, const Player& player, double from, double to) {
        const auto track = tracks.find(player.id);
        const int slot = SlotOfPlayer(s, player.id);
        if (track == tracks.end() || slot < 0) return {};
        MapHitFinder finder{s, fight, tracks, player, track->second, static_cast<std::uint8_t>(slot), 0, LookOf(player)};
        finder.teams.fill(-1);
        const auto ids = s.streams->PlayerIds();
        for (std::size_t each = 0; each < ids.size(); ++each)
            if (const Player* other = PlayerById(s, ids[each])) finder.teams[each] = other->team;

        const auto all = s.streams->Of(slot).shots.View();
        const double lead = ActionsLead(s, player.id);
        const OwnDoings* const pressed = OwnDoingsOf(s, player.id);
        const double off = pressed ? LongestAnswer : 0;
        for (const ShotRecord& shot : Window(all, static_cast<float>(from + lead - off), static_cast<float>(to + lead + off))) {
            const auto index = static_cast<std::size_t>(&shot - all.data());
            finder.lead = LeadOfShot(pressed, all, index, lead);
            const double shown = shot.at - finder.lead;
            if (shown < from || shown >= to) continue;
            const auto possessed = PossessedAt(player, track->second, shot.at);
            if (possessed && shot.at >= track->second.points[possessed->span.first].at) continue;
            const auto style = ChampionAssets::ReadShotStyle(shot.device, shot.mode, finder.look);
            if (style->kind == ChampionAssets::ShotKind::Unknown) {
                const ChampionAssets::AbilityShots unread{shot.device, finder.look};
                ChampionAssets::RequestAbilityShotStyles(std::span(&unread, 1));
                finder.found.known = false;
            } else if (style->kind != ChampionAssets::ShotKind::Flying) {
                finder.Instant(shot, index, *style);
            } else if (!(shot.flags & ShotRepeat) && !RecordedTwice(all, index)) {
                finder.Flying(shot, index, *style);
            }
        }
        const ServerShots spawned = ServerShotsOf(s);
        if (spawned.until < to) finder.found.known = false;
        for (const ServerShot& shot : Window(std::span(*spawned.all), static_cast<float>(from), static_cast<float>(to)))
            if (shot.owner == slot && shot.at >= from && shot.at < to) finder.Spawned(shot);
        return std::move(finder.found);
    }

    float StatusLeft(const PlayerStreams& streams, const EffectRecord& status, float clock) {
        const float began = ListedSince(streams.effectIndex.View(), streams.effects.View(), clock, [&status](const EffectRecord& each) { return each.group == status.group && each.slot == status.slot && each.extra == status.extra; });
        return 1 - (clock - began) / status.length;
    }

    namespace {
        std::vector<ChampionAssets::AbilityShots> FightWeapons(const Snapshot& s, const Fight& fight, double clock) {
            std::vector<ChampionAssets::AbilityShots> weapons;
            if (!s.streams) return weapons;
            const auto [from, to] = FightWindow(fight);
            const auto ids = s.streams->PlayerIds();
            for (std::size_t slot = 0; slot < ids.size(); ++slot) {
                const Player* player = PlayerById(s, ids[slot]);
                const ChampionAssets::Look owner = player ? LookOf(*player) : ChampionAssets::Look{};
                const auto add = [&weapons, &owner](int device) {
                    if (device > 0 && std::none_of(weapons.begin(), weapons.end(), [device](const auto& each) { return each.device == device; })) weapons.push_back({device, owner});
                };
                const auto all = s.streams->Of(static_cast<int>(slot)).shots.View();
                const auto shots = Window(all, static_cast<float>(from), static_cast<float>(to));
                if (const auto first = std::find_if(shots.begin(), shots.end(), PrimaryShot); first != shots.end()) add(first->device);
                for (const auto& shot : Window(all, static_cast<float>((std::max)(from, clock - ShotFlight::LongestFlight)), static_cast<float>((std::min)(to, clock))))
                    add(shot.device);
            }
            return weapons;
        }

        // How far the fades go on in this picture, and which opponents the map leaves in view for them: asked of the graphics
        // card, whose answers come a few pictures late, and until then or with atOnce worked out here.
        void TakeSights(const Snapshot& s, FightPicture& picture, BarFades& fades, int viewersTeam, int sideOf) {
            constexpr double ChestShare = 0.45;
            constexpr float LongestStep = 0.25f;
            const auto now = std::chrono::steady_clock::now();
            const auto moved = static_cast<float>(picture.clock - fades.clock);
            // While the match stands still they go on to where they lead.
            fades.step = moved > 0 ? moved : (std::min)(std::chrono::duration<float>(now - fades.at).count(), LongestStep);
            fades.at = now;
            fades.clock = picture.clock;
            std::erase_if(fades.outlines, [&fades](const auto& entry) { return entry.second.picture != fades.picture; });
            ++fades.picture;
            const int seenFor = picture.watching ? picture.watching : sideOf;
            fades.startOver = fades.watching != seenFor || moved < 0 || moved > LongestStep;
            if (fades.startOver) {
                fades.watching = seenFor;
                fades.shown.clear();
                fades.outlines.clear();
                FightView::ForgetSights();
            }

            const Position eye = FightView::EyeOf(picture.camera);
            const auto world = ShotFlight::WorldCollision();
            for (auto& [id, walker] : picture.walkers) {
                const Player& player = KnownPlayer(s, id);
                if (id == picture.watching || (viewersTeam >= 0 && player.team == viewersTeam)) continue;
                const double eyes = EyeHeight(player);
                const Position head{walker.at.x, walker.at.y, walker.at.z + eyes};
                const Position chest{walker.at.x, walker.at.y, walker.at.z + eyes * ChestShare};
                if (!fades.atOnce) picture.sights.push_back({id, head, chest});
                const auto answered = fades.atOnce ? std::nullopt : FightView::CanBeSeen(id);
                walker.inSight = answered ? *answered : world && (!world->Trace(eye, head) || !world->Trace(eye, chest));
            }
        }

        bool ActiveHarm(const EffectRecord& status) {
            constexpr std::int32_t Active = 1 << 25;
            return !(status.extra & EffectFromFriend) && (status.extra & Active);
        }

        bool HealingCutAt(const PlayerStreams& streams, float clock) {
            for (const EffectRecord& status : ListAt(streams.effectIndex.View(), streams.effects.View(), clock)) {
                if (!ActiveHarm(status) || !ChampionAssets::KindOfStatus(status.group).cutsHealing) continue;
                if (status.length <= 0 || StatusLeft(streams, status, clock) > 0) return true;
            }
            return false;
        }

        constexpr double OverlayAnchorHeight = 60;

        void TakeBars(const Snapshot& s, FightPicture& picture, BarFades& fades, const Outlines& outlines, bool enemiesShow, int viewersTeam) {
            constexpr float FadeInSeconds = 0.15f, FadeOutSeconds = 0.5f;
            const auto clock = static_cast<float>(picture.clock);
            const Position eye = FightView::EyeOf(picture.camera);
            const float seenWithin = picture.camera.darkness.density > 0 ? picture.camera.darkness.from : FLT_MAX;
            for (const auto& [id, walker] : picture.walkers) {
                const Player& player = KnownPlayer(s, id);
                const bool ally = viewersTeam >= 0 && player.team == viewersTeam;
                const PlayerStreams* streams = s.StreamsOf(id);
                const VitalsRecord* vitals = streams ? Playback::HealthAt(streams->vitals.View(), clock) : nullptr;
                if (!vitals) continue;
                const bool alive = vitals->health > 0 && !Playback::DeadAt(streams->state.View(), clock);
                const auto [fade, first] = fades.shown.try_emplace(id, 0.0f);
                float& shown = fade->second;
                const auto distance = static_cast<float>(std::hypot(walker.at.x - eye.x, walker.at.y - eye.y));
                if (!alive) {
                    shown = 0;
                } else if (ally) {
                    shown = 1;
                } else {
                    const bool seen = walker.inSight && distance < seenWithin && !Playback::StealthedAt(streams->state.View(), clock);
                    if (first && (fades.startOver || fades.atOnce)) shown = seen ? 1.0f : 0.0f;
                    shown = seen ? (std::min)(1.0f, shown + fades.step / FadeInSeconds) : (std::max)(0.0f, shown - fades.step / FadeOutSeconds);
                }
                const bool throughWalls = viewersTeam < 0 || ally || enemiesShow;
                const Playback::BarShape shape = BarOf(player, *vitals, Playback::TrailAt(streams->vitals.View(), clock));
                FightBar bar{id, {walker.at.x, walker.at.y, walker.at.z + OverlayAnchorHeight}, distance, shape, shown, throughWalls, Playback::StreakAt(streams->state.View(), clock)};
                bar.pastFullDamage = !ally && outlines.PastFullDamage(walker.at);
                bar.healingCut = ally && HealingCutAt(*streams, clock);
                picture.bars.push_back(bar);
            }

            std::sort(picture.bars.begin(), picture.bars.end(), [](const FightBar& a, const FightBar& b) { return a.distance > b.distance; });
        }

        void TakeDeadMarks(const Snapshot& s, const std::map<int, FightPose::Track>& dead, FightPicture& picture, int viewersTeam) {
            constexpr float FadeInSeconds = 0.25f;
            const auto clock = static_cast<float>(picture.clock);
            const Position eye = FightView::EyeOf(picture.camera);
            for (const auto& [id, track] : dead) {
                const PlayerStreams* streams = s.StreamsOf(id);
                if (id == picture.watching || KnownPlayer(s, id).team != viewersTeam || !streams) continue;
                const auto states = streams->state.View();
                if (!Playback::DeadAt(states, clock)) continue;
                // It stays where they were last alive, however far the body falls.
                const Position& at = track.fall->from;
                const float since = Playback::DeadOrAliveSince(states, clock), left = Playback::RespawnInAt(states, clock);
                const auto distance = static_cast<float>(std::hypot(at.x - eye.x, at.y - eye.y));
                picture.deadMarks.push_back({id, {at.x, at.y, at.z + OverlayAnchorHeight}, distance, left > 0 ? left / (clock + left - since) : 0, (std::min)((clock - since) / FadeInSeconds, 1.0f)});
            }
        }

    } // namespace

    std::vector<float> TakeHitsShown(const Snapshot& s, int player, double clock) {
        constexpr float Shows = 3, Settle = 1;
        std::vector<float> shown;
        if (!s.streams) return shown;
        const int slot = SlotOfPlayer(s, player);
        const Player* target = PlayerById(s, player);
        if (slot < 0 || !target) return shown;
        float next = -FLT_MAX;
        for (const auto& hit : Window(s.streams->Combat().View(), static_cast<float>(clock) - Shows - Settle, static_cast<float>(clock))) {
            if (!HitCode(hit) || hit.target != slot || hit.at < next) continue;
            const Player* attacker = PlayerById(s, PlayerOfSlot(s, hit.source));
            if (!attacker || attacker->team == target->team) continue;
            const auto theirs = ChampionAssets::ReadAbilityEffects(LookOf(*attacker));
            next = hit.at + (theirs ? theirs->takeHitDelay : ChampionAssets::AbilityEffects().takeHitDelay);
            if (hit.at >= clock - Shows) shown.push_back(hit.at);
        }
        return shown;
    }

    namespace {
        // The game's numbers for a hit (UTgEffectDamage.SendDamageMessages): what it took of the shield and of the health, never
        // more than was left. A crit or a headshot has both in one number, any other hit one for each.
        template<typename Show>
        void NumbersOfHit(const Snapshot& s, const CombatRecord& record, const Show& show) {
            constexpr std::uint8_t Crit = 1, Headshot = 2, Capped = 64;
            if (record.flags & CombatShieldHit) return show(NumberLook::Shield, record.amount);
            if (record.flags & Capped) return show(NumberLook::Capped, record.amount);
            if (record.amount <= 0) return show(NumberLook::Immune, record.amount);
            const PlayerStreams* target = s.StreamsOf(PlayerOfSlot(s, record.target));
            const VitalsRecord* before = target ? LastAt(target->vitals.View(), std::nextafter(record.at, -FLT_MAX)) : nullptr;
            const float shield = before ? (std::min)(record.amount, static_cast<float>(before->shield)) : 0;
            const float health = before && before->health > 0 ? (std::min)(record.amount - shield, static_cast<float>(before->health)) : record.amount - shield;
            if (record.flags & (Headshot | Crit)) return show(record.flags & Headshot ? NumberLook::Headshot : NumberLook::Crit, shield + health);
            if (health > 0) show(NumberLook::Damage, health);
            if (shield > 0) show(NumberLook::Shield, shield);
        }

        void TakeNumbers(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, FightPicture& picture) {
            if (!s.streams || !picture.watching) return;
            const auto clock = static_cast<float>(picture.clock);
            const auto combat = s.streams->Combat().View();
            const Position eye = FightView::EyeOf(picture.camera);
            const auto standing = [&](int player, float at) -> std::optional<Position> {
                const auto track = tracks.find(player);
                return track == tracks.end() ? std::nullopt : StandingAt(track->second, at);
            };

            // A shield's or a turret's number rises from where it was hit, a player's from over their point.
            const auto placed = [&](FightNumber number, const Position& where, double anchor = OverlayAnchorHeight) {
                const auto& moved = number.motion.moved;
                number.at = {where.x + moved.x, where.y + moved.y, where.z + anchor + moved.z};
                number.distance = static_cast<float>(std::hypot(where.x - eye.x, where.y - eye.y));
                picture.numbers.push_back(number);
            };

            std::map<std::pair<int, std::int32_t>, int> onDevice;
            const auto recent = Window(combat, clock - Playback::DamageLife, clock);
            for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
                const bool hit = HitCode(*record);
                const float age = clock - record->at;
                if (!hit && (record->code != static_cast<std::uint8_t>(EventCode::Healed) || age > Playback::HealingLife)) continue;
                // The game shows its own player's hits only, never a summon's.
                if (hit && SummonOf(*record)) continue;
                const int source = PlayerOfSlot(s, record->source), target = PlayerOfSlot(s, record->target);
                const bool onThing = hit && record->target == NoStreamPlayer;
                const Player* victim = PlayerById(s, target);
                if (!onThing && (!victim || HiddenWhileFightRuns(s, fight, *victim))) continue;
                if (source != picture.watching || target == picture.watching) continue;
                auto where = onThing ? std::nullopt : standing(target, record->at);
                if (!where && KnownSpot({record->x, record->y, record->z})) where = Position{record->x, record->y, record->z};
                if (!where) continue;
                const auto seed = static_cast<std::uint64_t>(&*record - combat.data());
                const auto show = [&](NumberLook look, const Playback::NumberMotion& motion, float amount) { placed({.motion = motion, .look = look, .amount = static_cast<int>(std::lround(amount))}, *where, onThing ? 0 : OverlayAnchorHeight); };
                if (!hit) {
                    show(NumberLook::Healing, Playback::HealingNumberAt(seed, age, record->amount), record->amount);
                    continue;
                }
                constexpr std::uint64_t ShieldSeeds = 1ull << 41;
                NumbersOfHit(s, *record, [&](NumberLook look, float amount) {
                    if (++onDevice[{target, record->device}] > Playback::MostNumbersPerDevice) return;
                    show(look, Playback::DamageNumberAt(look == NumberLook::Shield ? seed | ShieldSeeds : seed, age, amount), amount);
                });
            }

            // "CRIT!" when the eyes' own crit count steps, over whoever they hit last.
            if (const PlayerStreams* streams = s.StreamsOf(picture.watching)) {
                constexpr float LastHitBefore = 0.5f, HitMayLag = 0.1f;
                constexpr std::uint64_t CritSeeds = 1ull << 40;
                const int slot = SlotOfPlayer(s, picture.watching);
                const auto states = streams->state.View();
                const auto crits = [](const PlayerStateRecord& record) { return (record.flags >> StateCritShift) & 3u; };
                for (const auto& record : Window(states, clock - Playback::CritLife, clock)) {
                    const auto index = static_cast<std::size_t>(&record - states.data());
                    if (!index || crits(record) == crits(states[index - 1])) continue;
                    const auto around = Window(combat, record.at - LastHitBefore, record.at + HitMayLag);
                    const auto last = std::find_if(around.rbegin(), around.rend(), [slot](const CombatRecord& each) { return HitCode(each) && !SummonOf(each) && each.source == slot && each.target != NoStreamPlayer && each.target != slot; });
                    if (last == around.rend()) continue;
                    const Player* victim = PlayerById(s, PlayerOfSlot(s, last->target));
                    const auto where = victim && !HiddenWhileFightRuns(s, fight, *victim) ? standing(victim->id, last->at) : std::nullopt;
                    if (!where) continue;
                    FightNumber number;
                    number.look = NumberLook::CritText;
                    number.motion = Playback::CritTextAt(CritSeeds + index, clock - record.at);
                    placed(number, *where);
                }
            }

            std::reverse(picture.numbers.begin(), picture.numbers.end());
        }

    } // namespace

    int WeaponAt(std::span<const ShotRecord> shots, float clock) {
        constexpr std::uint8_t WeaponSlot = 1;
        constexpr std::ptrdiff_t LongestLook = 64;
        const auto* last = LastAt(shots, clock);
        const std::ptrdiff_t next = last ? last - shots.data() + 1 : 0, count = static_cast<std::ptrdiff_t>(shots.size());
        for (std::ptrdiff_t index = next - 1; index >= 0 && index >= next - LongestLook; --index)
            if (shots[static_cast<std::size_t>(index)].slot <= WeaponSlot) return shots[static_cast<std::size_t>(index)].device;
        for (std::ptrdiff_t index = next; index < count && index < next + LongestLook; ++index)
            if (shots[static_cast<std::size_t>(index)].slot <= WeaponSlot) return shots[static_cast<std::size_t>(index)].device;
        return 0;
    }

    int MagazineAt(std::span<const PlayerStateRecord> states, int weapon, float clock) {
        constexpr float Lately = 120;
        const auto* state = LastAt(states, clock);
        int most = state && state->maxAmmo > 0 ? state->maxAmmo : weapon ? ChampionAssets::ReadShotStyle(weapon, 0)->clip : 0;
        if (most > 0)
            for (const PlayerStateRecord& record : Window(states, clock - Lately, clock))
                most = (std::max<int>)(most, record.ammo);
        return most;
    }

    namespace {
        float LongestRunOf(const Streams& streams, int player, std::uint8_t equipSlot) {
            struct Read {
                const Streams* streams = nullptr;
                float firstAt = 0;
                std::size_t read = 0;
                float open = -1, longest = 0;
            };

            static std::map<std::pair<int, std::uint8_t>, Read> reads;
            const auto flash = streams.Flash().View();
            if (flash.empty()) return 0;
            Read& read = reads[{player, equipSlot}];
            if (read.streams != &streams || read.firstAt != flash.front().at || read.read > flash.size()) read = {&streams, flash.front().at};
            for (; read.read < flash.size(); ++read.read) {
                const FlashRecord& event = flash[read.read];
                if (event.player != player || event.slot != equipSlot) continue;
                const auto code = static_cast<EventCode>(event.code);
                if (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti) {
                    if (read.open < 0) read.open = event.at;
                } else if (code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) {
                    if (read.open >= 0) read.longest = (std::max)(read.longest, event.at - read.open);
                    read.open = -1;
                }
            }
            return read.longest;
        }

        std::vector<FightHud::CastBar> CastBarsAt(const Snapshot& s, const PlayerStreams& streams, int slot, const FightHud& hud, int champion, float clock) {
            constexpr float LongestBar = 30, RefireWindow = 1.5f;
            constexpr std::size_t MostBars = 3;
            constexpr std::array<std::uint8_t, 11> Order{1, 3, 2, 4, 16, 26, 5, 19, 20, 21, 22};
            struct Activation {
                float start = -1, refire = 0, fire = -1, end = -1;
                int mode = 0;
            };

            std::array<Activation, Order.size()> activations;
            for (const FlashRecord& event : Window(s.streams->Flash().View(), clock - LongestBar, clock)) {
                if (event.player != slot) continue;
                const auto place = std::find(Order.begin(), Order.end(), event.slot);
                if (place == Order.end()) continue;
                Activation& activation = activations[static_cast<std::size_t>(place - Order.begin())];
                const auto code = static_cast<EventCode>(event.code);
                if (code == EventCode::Start) {
                    activation = {event.at, event.value, -1, -1, event.mode};
                } else if (code == EventCode::Fire || code == EventCode::FireNoSim || code == EventCode::FireMulti) {
                    // A fire with no start before it is a device another one sets off, as Blink does Wormhole.
                    if (activation.end >= 0 || (activation.start < 0 && activation.fire < 0)) activation = {-1, 0, event.at, -1, event.mode};
                    if (activation.fire < 0) activation.fire = event.at;
                } else if (code == EventCode::Stop || code == EventCode::Interrupt || code == EventCode::InterruptAlternate) {
                    if (activation.start >= 0 || activation.fire >= 0) activation.end = event.at;
                }
            }
            const HudArt::ChampionDevices table = HudArt::DevicesOf(champion);
            const auto deviceOf = [&](std::uint8_t equipSlot) {
                if (const int index = AbilityIndex(equipSlot); index >= 0)
                    if (const auto* last = LastAt(streams.abilities[static_cast<std::size_t>(index)].View(), clock); last && last->device) return static_cast<int>(last->device);
                switch (equipSlot) {
                    case 1:
                        return hud.weapon ? hud.weapon : table.weapon;
                    case 2:
                        return table.ultimate;
                    case 3:
                        return table.q;
                    case 4:
                        return table.f;
                    case 16:
                        return table.altFire;
                    default:
                        return 0;
                }
            };

            using Bar = ChampionAssets::DeviceView::TimerBar;
            std::vector<FightHud::CastBar> bars;
            for (std::size_t index = 0; index < Order.size() && bars.size() < MostBars; ++index) {
                const Activation& activation = activations[index];
                if (activation.start < 0 && activation.fire < 0) continue;
                const int device = deviceOf(Order[index]);
                if (!device) continue;
                const auto view = ChampionAssets::ReadDeviceView(device);
                if (!view->known) ChampionAssets::RequestDeviceViews({&device, 1});
                if (view->timerBar == Bar::None || view->timerBar == Bar::FireHold) continue;
                if (view->timerBar != Bar::Period && activation.end >= 0 && clock >= activation.end) continue;
                const auto times = static_cast<std::size_t>(activation.mode) < view->modeTimes.size() ? view->modeTimes[static_cast<std::size_t>(activation.mode)] : ChampionAssets::DeviceView::ModeTimes{};
                const bool timed = activation.start >= 0 && activation.refire > 0 && activation.refire < LongestBar;
                const float fired = activation.fire >= 0 ? activation.fire : activation.start >= 0 ? activation.start + times.preHit : -1;
                float from = -1, until = -1;
                switch (view->timerBar) {
                    case Bar::PreHit:
                        if (activation.start >= 0) from = activation.start, until = fired;
                        break;
                    case Bar::PostHit:
                        if (timed) from = fired, until = activation.start + activation.refire;
                        break;
                    case Bar::Persist:
                        if (activation.fire >= 0) from = activation.fire, until = from + times.persist;
                        break;
                    case Bar::Refire:
                        if (activation.start >= 0) from = activation.start, until = from + (times.refire > 0 ? times.refire : RefireWindow);
                        break;
                    case Bar::Custom:
                        if (timed) {
                            from = fired, until = activation.start + activation.refire;
                        } else if (activation.start < 0) {
                            from = activation.fire, until = from + (std::min)(LongestRunOf(*s.streams, slot, Order[index]), LongestBar);
                        }
                        break;
                    case Bar::Period:
                        if (times.preHit > 0 && activation.fire < 0) break;
                        for (const FlashRecord& event : Window(s.streams->Flash().View(), clock - LongestBar, clock)) {
                            if (event.player != slot || event.slot != Order[index] || static_cast<EventCode>(event.code) != EventCode::Start) continue;
                            const float began = event.at + times.preHit;
                            if (began >= until) from = began, until = began + times.persist;
                        }
                        break;
                    default:
                        break;
                }
                if (from < 0 || until <= from || clock < from || clock >= until) continue;
                const float left = (until - clock) / (until - from);
                bars.push_back({device, view->timerBarFills ? 1 - left : left});
            }
            return bars;
        }

        struct StatusSignLook {
            int behavior = 0;
            HudArt::Piece icon = HudArt::Piece::Count;
            const char* name = "";
        };

        // UIHudDebuff's signs by what a status behaves as. Any other status has one only for cutting the healing its victim takes.
        const StatusSignLook* SignOfStatus(int group) {
            using HudArt::Piece;
            static constexpr StatusSignLook ReducedHealing{15368, Piece::ReducedHealingSign, "REDUCED HEALING"};
            static constexpr auto Looks = std::to_array<StatusSignLook>({
                {10048, Piece::SlowedSign, "SLOWED"},
                {10049, Piece::StunnedSign, "STUNNED"},
                {10050, Piece::RootedSign, "ROOTED"},
                {10051, Piece::FearedSign, "FEARED"},
                {10053, Piece::SilencedSign, "SILENCED"},
                {10423, Piece::DisarmedSign, "DISARMED"},
                {10585, Piece::CrippledSign, "CRIPPLED"},
                {10858, Piece::BurningSign, "BURNING"},
                {10859, Piece::ReducedHealingSign, "POISONED"},
                {15009, Piece::DazedSign, "DAZED"},
                {15011, Piece::ConfusedSign, "CONFUSED"},
                {15017, Piece::FrozenSign, "FROZEN"},
                {15026, Piece::BleedingSign, "BLEEDING"},
                {15051, Piece::PolymorphSign, "POLYMORPH"},
                {15184, Piece::RevealedSign, "REVEALED"},
                {15294, Piece::MarkedSign, "REVEALED"},
                ReducedHealing,
                {15506, Piece::RevealedSign, "REVEALED"},
                {16608, Piece::StunnedSign, ""},
                {17486, Piece::BanishedSign, "BANISHED"},
                {17706, Piece::ReducedHealingSign, "REDUCED HEALING"},
            });
            const ChampionAssets::StatusKind kind = ChampionAssets::KindOfStatus(group);
            const auto look = std::ranges::find(Looks, kind.behavior, &StatusSignLook::behavior);
            if (look != Looks.end()) return &*look;
            return kind.cutsHealing ? &ReducedHealing : nullptr;
        }

        // Active statuses that do no good, in the order of the effect list. Those with the same icon share a sign, and one that
        // lasts until its cause is gone has an empty ring.
        std::vector<FightHud::StatusSign> StatusSignsAt(const PlayerStreams& own, float clock) {
            constexpr std::size_t MostSigns = 3;
            constexpr std::array<std::array<float, MostSigns>, MostSigns> Middles{{{960}, {840, 1080}, {960, 1200, 720}}};
            std::vector<FightHud::StatusSign> signs;
            for (const EffectRecord& entry : ListAt(own.effectIndex.View(), own.effects.View(), clock)) {
                if (!ActiveHarm(entry)) continue;
                const StatusSignLook* look = SignOfStatus(entry.group);
                if (!look) continue;
                const float left = entry.length > 0 ? StatusLeft(own, entry, clock) : 0;
                if (entry.length > 0 && left <= 0) continue;
                if (const auto same = std::ranges::find(signs, look->icon, &FightHud::StatusSign::icon); same != signs.end())
                    same->left = (std::max)(same->left, left);
                else if (signs.size() < MostSigns)
                    signs.push_back({look->icon, look->name, left});
            }
            for (std::size_t place = 0; place < signs.size(); ++place)
                signs[place].middle = Middles[signs.size() - 1][place];
            return signs;
        }

        // The places fade, not the signs: what stays moves up at once, and the last place goes with the sign it held.
        std::vector<FightHud::StatusSign> FadedStatusSigns(const PlayerStreams& own, float clock) {
            constexpr float FadeSeconds = 0.05f, Exact = 0.002f;
            auto signs = StatusSignsAt(own, clock);
            const auto before = StatusSignsAt(own, clock - FadeSeconds);
            if (before.size() == signs.size()) return signs;
            // The list changes them, and so does the time of one that runs out.
            float from = clock - FadeSeconds, changed = clock;
            while (changed - from > Exact) {
                const float middle = (from + changed) / 2;
                (StatusSignsAt(own, middle).size() == signs.size() ? changed : from) = middle;
            }
            const float faded = (clock - changed) / FadeSeconds;
            for (std::size_t place = before.size(); place < signs.size(); ++place)
                signs[place].alpha = faded;
            for (std::size_t place = signs.size(); place < before.size(); ++place) {
                signs.push_back(before[place]);
                signs.back().alpha = 1 - faded;
            }
            return signs;
        }

        // Heals onto the player back to a pause long enough that the feed was empty, as far back as the game would still show.
        Playback::HealFeedShown HealFeedOf(const Snapshot& s, int slot, float clock) {
            constexpr float LongestLook = 30;
            const auto combat = s.streams->Combat().View();
            const auto recent = Window(combat, clock - LongestLook, clock);
            std::vector<Playback::Heal> heals;
            for (auto record = recent.rbegin(); record != recent.rend(); ++record) {
                if ((heals.empty() ? clock : heals.back().at) - record->at >= Playback::HealFeedQuiet) break;
                if (record->code != static_cast<std::uint8_t>(EventCode::Healed) || record->target != slot || record->source == NoStreamPlayer) continue;
                heals.push_back({record->at, record->requested, record->amount, record->source, static_cast<std::uint64_t>(&*record - combat.data())});
            }
            if (heals.empty()) return {};
            std::reverse(heals.begin(), heals.end());
            return Playback::HealFeedAt(heals, clock);
        }

        // What shows round the crosshair of the hits the player in this slot landed and took.
        void TakeHits(const Snapshot& s, const Fight& fight, const FightPicture& picture, int slot, FightHud& hud) {
            constexpr float LongestShown = 2.75f, MarkerSeconds = 0.5f, SameHit = 0.1f, SameDamage = 0.2f, Pi = 3.14159265f, SameWay = 3 * Pi / 180;
            constexpr std::uint8_t Headshot = 2;
            const auto clock = static_cast<float>(picture.clock);
            const Position eye = FightView::EyeOf(picture.camera);
            const auto combat = s.streams->Combat().View();
            for (const CombatRecord& record : Window(combat, clock - LongestShown, clock)) {
                const float age = clock - record.at;
                // A summon's hits show nothing on its owner's screen.
                if (HitCode(record) && !SummonOf(record) && record.source == slot && record.target != slot && age < MarkerSeconds) hud.hit = FightHud::HitMarker{age, record.amount + (hud.hit ? hud.hit->damage : 0), (record.flags & Headshot) != 0};
                // The mark points to the place their own pawn is told, which for a blast is the blast's and not its thrower's.
                if (record.code != static_cast<std::uint8_t>(EventCode::DamageReceived) || record.target != slot || record.amount <= 0) continue;
                const auto around = Window(combat, record.at - SameDamage, record.at + SameDamage);
                const auto dealt = std::find_if(around.begin(), around.end(), [&](const CombatRecord& other) { return HitCode(other) && other.target == slot && other.amount == record.amount; });
                const Player* attacker = dealt != around.end() ? PlayerById(s, PlayerOfSlot(s, dealt->source)) : nullptr;
                if (attacker ? HiddenWhileFightRuns(s, fight, *attacker) : FightStillRunning(s, fight)) continue;
                const int device = dealt != around.end() ? dealt->device : 0;
                const auto view = ChampionAssets::ReadDeviceView(device);
                if (device && !view->known) ChampionAssets::RequestDeviceViews({&device, 1});
                const auto kind = Playback::HitBearingOf(record.amount, view->explodes);
                if (age >= kind.life) continue;
                auto angle = static_cast<float>(std::remainder(std::atan2(record.y - eye.y, record.x - eye.x) - picture.camera.yaw, 2.0 * Pi));
                // The lighter ones are thrown a little off, by up to 12, 6 and 3 degrees.
                if (!view->explodes) {
                    Playback::Random random(static_cast<std::uint64_t>(&record - combat.data()));
                    const float roll = random.Unit(), off = (1 + 0.5f * roll) * roll * 8 * Pi / 180 / static_cast<float>(1 << kind.mark);
                    angle += random.Below(2) ? off : -off;
                }

                const bool shown = std::any_of(hud.bearings.begin(), hud.bearings.end(), [&](const FightHud::HitBearing& other) { return other.kind.mark == kind.mark && other.age - age < SameHit && std::abs(std::remainder(other.angle - angle, 2 * Pi)) < SameWay; });
                if (!shown) hud.bearings.push_back({angle, age, kind});
            }
        }

        // What is left of the time without a fight until healing sets in. The game leaves out the first of it, brings the bar
        // in over half a second and shows none to somebody unhurt.
        std::optional<FightHud::CombatBar> CombatBarAt(std::span<const MeterRecord> meters, const FightHud& hud, float clock) {
            constexpr float Whole = 5, Shown = 0.85f, FadeRate = 4;
            const auto* record = LastAt(meters, clock);
            if (!record || !hud.state || !(hud.state->flags & StateInCombat) || !hud.vitals || hud.vitals->health >= hud.vitals->maxHealth) return std::nullopt;
            while (record != meters.data() && record[-1].nonce == record->nonce)
                --record;
            const float share = (record->combatTime - (clock - record->at)) / Whole;
            if (share <= 0 || share >= Shown) return std::nullopt;
            return FightHud::CombatBar{share, 1 - std::exp(-FadeRate * (Shown - share) * Whole)};
        }

        // Of the named parts of the map that a player's pawn reaches into, the one it came into last (RefreshMapCalloutText).
        std::string_view AreaOf(const ObjectiveMap::Map& map, std::span<const TrackRecord> points, float clock, const Position& at, const ChampionAssets::Model& model) {
            const auto touches = [half = std::array{model.radius, model.radius, model.halfHeight}](const ObjectiveMap::Area& area, const auto& place) { return area.Touches({static_cast<float>(place.x), static_cast<float>(place.y), static_cast<float>(place.z)}, half); };
            constexpr float LongestInBoth = 60; // Seconds. In 75 matches nobody stayed in two at once for 30.
            const auto before = Window(points, clock - LongestInBoth, clock);
            const ObjectiveMap::Area* newest = nullptr;
            for (const ObjectiveMap::Area& area : map.areas) {
                if (!touches(area, at)) continue;
                bool newer = !newest;
                for (auto point = before.rbegin(); !newer && point != before.rend(); ++point) {
                    const bool inNewest = touches(*newest, *point);
                    if (inNewest && touches(area, *point)) continue;
                    newer = inNewest;
                    break;
                }
                if (newer) newest = &area;
            }
            return newest ? std::string_view(newest->name) : std::string_view();
        }

        // Each mark keeps the place it took as it came, the first that was free (UIScene_UIHudSkillsBase).
        std::array<FightHud::Mark, 6> MarksAt(std::span<const MarksRecord> records, float clock) {
            std::array<FightHud::Mark, 6> places{};
            const auto until = std::ranges::upper_bound(records, clock, {}, &MarksRecord::at);
            auto from = until;
            while (from != records.begin() && std::ranges::any_of(from[-1].markedBy, [](std::uint8_t marked) { return marked != 0; }))
                --from;
            for (; from != until; ++from) {
                for (FightHud::Mark& place : places)
                    if (place.type && !from->markedBy[place.type - 1]) place = {};
                for (std::uint8_t type = 1; type <= std::size(from->markedBy); ++type) {
                    if (!from->markedBy[type - 1] || std::ranges::find(places, type, &FightHud::Mark::type) != places.end()) continue;
                    const auto free = std::ranges::find(places, 0, &FightHud::Mark::type);
                    if (free != places.end()) *free = {type, clock - from->at};
                }
            }
            return places;
        }

        // Whether the blade Tiberius's alternate fire throws is away, from its throw until it is back and the device cools down
        // (TgDevice_TigronHeavyBlade.BladeIsAway).
        bool BladeAway(std::span<const AbilityRecord> altFire, float clock, float acting) {
            constexpr float LongestAway = 20;
            for (const AbilityRecord& record : std::views::reverse(Window(altFire, acting - LongestAway, acting))) {
                const auto code = static_cast<EventCode>(record.code);
                if (code == EventCode::Cooldown && record.at <= clock) return false;
                if (code == EventCode::Fire && record.mode == 0) return true;
            }
            return false;
        }

        // The squares of the ability row and what stands beside it: the other stance's two, or VII's other fire modes.
        void TakeSquares(const PlayerStreams& streams, const FightPose::Doings& doings, const Player& watched, const ChampionAssets::Model* model, float clock, float acting, FightHud& hud) {
            constexpr std::size_t AltFire = 0, Q = 1, Ultimate = 3; // As ChampionMoves::AbilityChains.
            constexpr int AltFireSquare = 1, QSquare = 3;
            const auto squaresOf = [&](SquaresStance stance) { return AbilitySquaresAt(streams, doings, hud, watched.profile, stance, acting, acting - clock); };
            const auto usedOnce = [&](std::size_t ability) { return FightPose::FirstFireOf(doings.abilities[ability], {0, FLT_MAX}, acting) <= acting; };
            if (HudArt::DevicesOf(watched.profile).secondWeapon) {
                const auto told = model ? FightPose::InSecondStance(model->moves.abilities, doings, clock) : std::nullopt;
                // Koga's and Strix's Q goes on for as long as they are in the second, and so does Tiberius's ultimate.
                const bool byUltimate = watched.champion == "Tiberius";
                const std::size_t change = byUltimate ? Ultimate : Q;
                const auto use = FightPose::LatestUse(doings, change, acting);
                const bool inUse = use && acting < use->end;
                hud.secondStance = told.value_or(inUse);
                if (use && !byUltimate) hud.stanceAge = acting - (told || inUse ? use->start : use->end);
                hud.changedOnce = usedOnce(change);
                // The rounds are the first weapon's.
                if (hud.secondStance) hud.reload.rounds = 0;
                // Imani's and Tiberius's devices refuse to fire in the stance they are not of.
                const auto other = squaresOf({!hud.secondStance, told || byUltimate});
                std::copy_n(other.begin(), hud.otherStance.size(), hud.otherStance.begin());
                if (byUltimate ? BladeAway(doings.abilities[AltFire], clock, acting) : hud.secondStance) hud.pawnIconSquare = byUltimate ? AltFireSquare : QSquare;
            } else if (watched.champion == "VII") {
                hud.fireMode = FireModeAt(streams, acting);
                hud.changedOnce = usedOnce(AltFire);
            }
            hud.squares = squaresOf({hud.secondStance});
        }

        void TakeHud(const Snapshot& s, const Fight& fight, const std::map<int, FightPose::Track>& tracks, FightPicture& picture) {
            // The death screen takes a moment to replace it.
            const bool shows = !picture.watchedDead || (picture.deathScreen && picture.deathScreen->shown < 1);
            const PlayerStreams* streams = picture.watching && shows && s.streams ? s.StreamsOf(picture.watching) : nullptr;
            if (!streams) return;
            const auto clock = static_cast<float>(picture.clock);
            // What their game did is at acting; their health and what hit them came as recorded.
            const double exactActing = picture.clock + ActionsLead(s, picture.watching);
            const auto acting = static_cast<float>(exactActing);
            const int slot = SlotOfPlayer(s, picture.watching);
            const Player* watched = PlayerById(s, picture.watching);
            FightHud hud;
            if (const auto* vitals = Playback::HealthAt(streams->vitals.View(), clock)) {
                hud.vitals = *vitals;
                hud.bar = Playback::PanelBarAt(streams->vitals.View(), clock, watched && watched->champion == "Lillith");
            }
            const auto states = streams->state.View();
            if (const auto* state = LastAt(states, clock)) {
                hud.state = *state;
                const auto upTo = states.first(static_cast<std::size_t>(state - states.data()) + 1);
                hud.ammoRecorded = std::any_of(upTo.rbegin(), upTo.rend(), [](const PlayerStateRecord& record) { return record.ammo != 0; });
            }
            hud.combat = CombatBarAt(streams->meters.View(), hud, clock);
            const float ultSince = Playback::UltSince(states, clock);
            hud.ultAge = clock - ultSince;
            if (const auto* state = LastAt(states, ultSince)) hud.ultFrom = state->ult;
            hud.streak = Playback::PanelStreakAt(states, clock);
            hud.weapon = WeaponAt(streams->shots.View(), acting);
            if (!hud.weapon && watched) hud.weapon = HudArt::DevicesOf(watched->profile).weapon;
            // Shots and reloads say the rounds as they happen, where the recorded count comes about once a second, if at all.
            hud.magazine = MagazineAt(states, hud.weapon, clock);
            const FightPose::Doings doings = HandDoingsOf(s, picture.watching, exactActing);
            if (const auto ammo = hud.state && hud.magazine > 0 ? FightPose::AmmoAt(doings, acting, hud.magazine, ChampionAssets::ReadDeviceView(hud.weapon)->modeAmmo) : std::nullopt) {
                hud.state->ammo = static_cast<std::int16_t>(*ammo);
                hud.ammoRecorded = true;
            }
            if (const auto* loadout = LastAt(streams->loadout.View(), clock)) hud.loadout = *loadout;
            if (const auto* scores = LastAt(streams->scores.View(), clock)) hud.credits = scores->credits;
            constexpr std::array<unsigned, 4> Slots{16, 2, 3, 4};
            for (std::size_t index = 0; index < Slots.size(); ++index)
                hud.abilities[index] = Playback::AbilityShownAt(streams->abilities[static_cast<std::size_t>(AbilityIndex(Slots[index]))].View(), acting, acting - clock);
            hud.reload = ReloadShownAt(doings, acting);
            // The rounds are away while the player rides.
            const auto track = tracks.find(picture.watching);
            if (track != tracks.end() && FightPose::MountedSince(track->second, picture.clock)) hud.reload.rounds = 0;
            if (watched) {
                const auto model = ChampionAssets::Read(LookOf(*watched)).model;
                TakeSquares(*streams, doings, *watched, model.get(), clock, acting, hud);
                hud.castBars = CastBarsAt(s, *streams, slot, hud, watched->profile, acting);
                // Sha Lin's, Atlas's and Imani's weapons charge while held (as ChampionMoves::TreePlays::chargeSeconds says).
                if (model) {
                    const auto map = ObjectiveMap::Get(s.map);
                    const auto body = track != tracks.end() ? BodyAt(track->second, clock) : std::nullopt;
                    if (map && body) hud.area = AreaOf(*map, streams->tracks.View(), clock, body->at, *model);

                    constexpr std::uint8_t WeaponEquip = 1;
                    const auto& tree = model->moves.tree;
                    auto charge = FightPose::ChargingAt(doings, WeaponEquip, tree.chargeSeconds, acting);
                    if (!charge) charge = FightPose::ChargingAt(doings, ChampionMoves::SupportEquipSlot, tree.supportChargeSeconds, acting);
                    if (charge) hud.charge = *charge;
                }
            }
            hud.statusSigns = FadedStatusSigns(*streams, clock);
            hud.marks = MarksAt(streams->marks.View(), clock);
            hud.healFeed = HealFeedOf(s, slot, clock);
            TakeHits(s, fight, picture, slot, hud);
            picture.hud = std::move(hud);
        }

        // The signs of the threats near the player (UIHudCenter's tick, client rva 0x1521af0).
        void TakeThreats(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, FightPicture& picture) {
            constexpr std::size_t Most = 10;
            constexpr double NearRadii = 1.66, ReachedSlack = 48;
            constexpr float NearScale = 1.25f, ReachedScale = 1.75f, Pulse = 0.5f;
            if (!picture.hud || picture.threats.empty()) return;
            const auto track = tracks.find(picture.watching);
            const auto body = track != tracks.end() ? BodyAt(track->second, static_cast<float>(picture.clock)) : std::nullopt;
            const auto model = ChampionAssets::Read(LookOf(KnownPlayer(s, picture.watching))).model;
            if (!body || !model) return;
            for (const Threat& threat : picture.threats) {
                using Light = FightHud::ThreatSign::Light;
                const double x = threat.at.x - body->at.x, y = threat.at.y - body->at.y, z = threat.at.z - body->at.z;
                const auto beyond = [](double way, float half) { return (std::max)(std::abs(way) - half, 0.0); };
                const double away = std::hypot(beyond(x, model->radius), beyond(y, model->radius), beyond(z, model->halfHeight));
                if (away > threat.radius * NearRadii) continue;
                const bool reached = away <= threat.radius + ReachedSlack;
                FightHud::ThreatSign sign;
                sign.icon = threat.icon;
                sign.light = !reached ? Light::Near : threat.flickers && std::sin(picture.clock * 20) >= 0 ? Light::Flicker : Light::Reached;
                sign.angle = static_cast<float>(std::atan2(y, x) - picture.camera.yaw);
                sign.scale = threat.scale * (reached ? ReachedScale - Pulse * static_cast<float>(std::abs(std::sin(picture.clock * 4))) : NearScale);
                picture.hud->threats.push_back(sign);
                if (picture.hud->threats.size() == Most) return;
            }
        }

        // Who polymorphed a player, as far as the recording says: the opponent whose ultimate came last before the change,
        // both polymorphs being ultimates'. Their skins pick the body the victim wears. Null when none was used in time.
        const Player* PolymorphedBy(const Snapshot& s, const Player& victim, float began) {
            // An ultimate thrown from afar lands this long after its use at most.
            constexpr double LongestLead = 6, Slack = 0.5;
            const Player* by = nullptr;
            double latest = began - LongestLead;
            for (const auto& use : s.ultimates) {
                if (use.at < latest || use.at > began + Slack) continue;
                const Player* user = PlayerById(s, use.player);
                if (!user || user->team == victim.team) continue;
                latest = use.at;
                by = user;
            }
            return by;
        }

        ChampionAssets::Look PolymorphShape(const Snapshot& s, const Player& victim, const FightPose::Polymorph& polymorph) {
            const Player* by = PolymorphedBy(s, victim, polymorph.began);
            return ChampionAssets::AssemblyLook(polymorph.assembly, by ? by->skin : 0, by ? by->weaponSkin : 0);
        }

        // Somebody dead, posed as their own body, in the one they fall to pieces in, once it is read.
        void FallToPieces(FightView::Actor& actor, std::vector<ChampionAssets::Look>& notLoaded) {
            auto look = actor.look;
            look.inPieces = true;
            const auto loaded = ChampionAssets::Read(look);
            if (loaded.model) {
                actor.look = std::move(look);
            } else if (loaded.status == ChampionAssets::Status::Loading) {
                notLoaded.push_back(std::move(look));
            }
        }

    } // namespace

    void RequestHudArt(const Snapshot& s, double moment) {
        struct HudArtCache {
            std::weak_ptr<const Streams> streams;
            std::uint64_t session = 0;
            double askedAt = -1000;
            std::array<std::size_t, StreamPlayers> loadoutScanned{};
            std::vector<int> loadoutDevices, loadoutItems;
        };

        static HudArtCache cache;
        static const Snapshot* askedSnapshot = nullptr;
        const bool sameRecording = s.streams ? (cache.streams.lock().get() == s.streams.get() && cache.session == s.session) : (askedSnapshot == &s && cache.session == s.session);
        if (sameRecording && std::abs(moment - cache.askedAt) < 1) return;
        if (!sameRecording) {
            cache = {};
            cache.streams = s.streams;
            cache.session = s.session;
        }

        askedSnapshot = &s;
        cache.askedAt = moment;
        const auto addDistinct = [](std::vector<int>& list, int value) {
            if (value <= 0) return;
            const auto at = std::lower_bound(list.begin(), list.end(), value);
            if (at == list.end() || *at != value) list.insert(at, value);
        };

        const auto clock = static_cast<float>(moment);
        std::vector<int> champions;
        champions.reserve(s.players.size());
        if (s.streams) {
            const auto ids = s.streams->PlayerIds();
            for (std::size_t slot = 0; slot < ids.size(); ++slot) {
                const auto& playerStreams = s.streams->Of(static_cast<int>(slot));
                const auto loadouts = playerStreams.loadout.View();
                for (std::size_t i = cache.loadoutScanned[slot]; i < loadouts.size(); ++i) {
                    for (const int dev : loadouts[i].devices)
                        addDistinct(cache.loadoutDevices, dev);
                    for (const int item : loadouts[i].items)
                        addDistinct(cache.loadoutItems, item);
                }
                cache.loadoutScanned[slot] = loadouts.size();
            }
        }

        std::vector<int> devices = cache.loadoutDevices;
        std::vector<std::pair<int, std::string>> portraits;
        std::vector<int> deathCards;
        for (const auto& [id, player] : s.players) {
            champions.push_back(player.profile);
            deathCards.push_back(player.deathCard);
            portraits.emplace_back(player.profile, player.champion);
            const PlayerStreams* streams = s.streams ? s.StreamsOf(id) : nullptr;
            if (!streams) continue;
            for (const auto& stream : streams->abilities)
                if (const auto* last = LastAt(stream.View(), clock)) addDistinct(devices, last->device);
        }

        HudArt::Request(champions, devices, cache.loadoutItems);
        HudArt::RequestDeadPortraits(portraits);
        HudArt::RequestDeathCards(deathCards);
        HudArt::RequestMovieArt(MovieArt::Art::SkillStates);
        HudArt::RequestMovieArt(MovieArt::Art::PlayerMarks);
        HudArt::RequestMovieArt(MovieArt::Art::WorldSigns);
        HudArt::RequestMovieArt(MovieArt::Art::ThreatArrow);
        HudFonts::Request();
        ObjectiveMap::Request(s.map);
    }

    namespace {
        // What is left of who is killed while frozen: special effect 6283, which TgPawn.PlayDyingEffects names itself.
        const Effects::Placed& IceShattering() {
            static const Effects::Placed effect{Effects::Intern("fx_generic_status.Particles.FX_Gen_Frozen_Death_A"), 1};
            return effect;
        }

        // What others see of a way through a portal: special effect 6693, which TgPawn.PlayTeleportEffects names itself.
        const Effects::Placed& PortalBurst() {
            static const Effects::Placed effect{Effects::Intern("FX_Generic_Combat.Particles.FX_Gen_Cbt_Teleported_3P_A"), 1};
            return effect;
        }
    } // namespace

    void PreloadMatch(const Snapshot& s, const Fight& fight, const Position& eye, double clock, bool models) {
        // Often enough that what one read reveals, as the effects of a champion's abilities, is asked for soon after, and
        // at once when the tool has read all it was asked, which the loading bar takes for the end unless more is asked.
        constexpr auto AskEvery = std::chrono::milliseconds(250);
        static std::chrono::steady_clock::time_point askedAt;
        static std::uint64_t askedWithRead = 0;
        const auto now = std::chrono::steady_clock::now();
        const auto backlog = GameFiles::ToolBacklog();
        const bool readAll = backlog.finished == backlog.posted && backlog.finished != askedWithRead;
        if (!readAll && now - askedAt < AskEvery) return;
        askedAt = now;
        askedWithRead = backlog.finished;
        std::vector<std::pair<double, const Player*>> players;
        players.reserve(s.players.size());
        if (models) {
            const auto tracks = FightTracks(s, fight);
            for (const auto& [id, player] : s.players) {
                if ((s.active && player.profile <= 0) || HiddenWhileFightRuns(s, fight, player)) continue;
                const auto track = tracks.find(id);
                const TrackRecord* point = track == tracks.end() ? nullptr : FightPose::PointAt(track->second, clock);
                if (!point && track != tracks.end() && !track->second.points.empty()) point = track->second.points.data();
                players.emplace_back(point ? std::hypot(point->x - eye.x, point->y - eye.y, point->z - eye.z) : DBL_MAX, &player);
            }

            std::stable_sort(players.begin(), players.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        } else {
            for (const auto& [id, player] : s.players) {
                if ((s.active && player.profile <= 0) || HiddenWhileFightRuns(s, fight, player)) continue;
                players.emplace_back(0.0, &player);
            }
        }

        std::vector<ChampionAssets::Look> looks;
        looks.reserve(players.size());
        for (const auto& [away, player] : players)
            looks.push_back(LookOf(*player));
        if (models) ChampionAssets::Request(looks);
        const bool championsRead = std::none_of(looks.begin(), looks.end(), [](const auto& look) { return ChampionAssets::Read(look).status == ChampionAssets::Status::Loading; });
        // In turn as each champion is read, not left for an idle tool behind every emote and hand: most killcams show
        // someone riding back from spawn.
        for (const auto& [away, player] : players)
            ChampionAssets::RequestMount(LookOf(*player), player->mountSkin);
        if (!s.streams || (!models && !championsRead)) return;

        // Kept sorted and distinct as they are read: a long match repeats the same few thousands of times.
        const auto add = [](auto& list, const auto& value) {
            const auto at = std::lower_bound(list.begin(), list.end(), value);
            if (at == list.end() || *at != value) list.insert(at, value);
        };

        struct PreloadState {
            std::weak_ptr<const Streams> streams;
            std::uint64_t session = 0;
            std::array<std::size_t, StreamPlayers> shots{}, emotes{}, loadouts{}, points{}, effects{};
            std::array<std::array<std::size_t, AbilityEquipSlots.size()>, StreamPlayers> abilities{};
            std::size_t deployables = 0, pieces = 0, serverShots = 0, projectiles = 0;
            std::vector<ChampionAssets::AbilityShots> devices, abilityShots;
            // Whose projectiles, by ProjectileRecord::fireMode, came with which radius, until their fire mode is read.
            std::vector<std::tuple<std::uint8_t, std::int32_t, float>> blasts;
            std::vector<int> weapons, loadoutDevices, statuses;
            std::vector<std::pair<int, int>> statusesOn; // With the slot of whoever had it, until their effects are asked for.
            std::vector<ChampionAssets::WornPiece> placed, pets;
            std::vector<ChampionAssets::Look> shapes; // What polymorphs turn players into.
        };

        static PreloadState state;
        if (state.streams.lock().get() != s.streams.get() || state.session != s.session) {
            state = {};
            state.streams = s.streams;
            state.session = s.session;
        }

        const auto ids = s.streams->PlayerIds();
        const auto slotOf = [&](int playerId) -> int {
            const auto found = std::find(ids.begin(), ids.end(), playerId);
            return found == ids.end() ? -1 : static_cast<int>(found - ids.begin());
        };

        // With the champion who fired each, whose weapon a device with no model of its own is drawn with.
        for (const auto& [away, player] : players) {
            const int slot = slotOf(player->id);
            if (slot < 0) continue;
            const auto& streams = s.streams->Of(slot);
            const auto look = LookOf(*player);
            const auto shots = streams.shots.View();
            for (std::size_t i = state.shots[slot]; i < shots.size(); ++i) {
                if (shots[i].device <= 0) continue;
                add(shots[i].slot > 1 ? state.abilityShots : state.devices, ChampionAssets::AbilityShots{shots[i].device, look});
                if (shots[i].slot <= 1) add(state.weapons, shots[i].device);
            }
            state.shots[slot] = shots.size();
            const auto loadouts = streams.loadout.View();
            for (std::size_t i = state.loadouts[slot]; i < loadouts.size(); ++i)
                for (const int device : loadouts[i].devices)
                    if (device > 0) add(state.loadoutDevices, device);
            state.loadouts[slot] = loadouts.size();
            const auto effects = streams.effects.View();
            for (std::size_t i = state.effects[slot]; i < effects.size(); ++i) {
                add(state.statuses, effects[i].group);
                add(state.statusesOn, std::pair{effects[i].group, slot});
            }
            state.effects[slot] = effects.size();
            for (std::size_t a = 0; a < streams.abilities.size(); ++a) {
                const auto uses = streams.abilities[a].View();
                for (std::size_t i = state.abilities[slot][a]; i < uses.size(); ++i)
                    if (uses[i].device > 0) add(state.devices, ChampionAssets::AbilityShots{uses[i].device, look});
                state.abilities[slot][a] = uses.size();
            }
            const auto polymorphed = [](const TrackRecord& point) { return (point.flags >> TrackPolymorphShift) & TrackPolymorphMask; };
            FightPose::Track track;
            track.points = streams.tracks.View();
            for (std::size_t i = state.points[slot]; i < track.points.size(); ++i) {
                if (!polymorphed(track.points[i]) || (i > 0 && polymorphed(track.points[i - 1]) == polymorphed(track.points[i]))) continue;
                if (const auto polymorph = FightPose::PolymorphAt(track, track.points[i].at)) add(state.shapes, PolymorphShape(s, *player, *polymorph));
            }
            state.points[slot] = track.points.size();
        }

        // A polymorph can be over in half a second: read right behind the champions, ahead of all their effects.
        ChampionAssets::Request(state.shapes);
        std::vector<std::shared_ptr<const ChampionModel::Body>> bodies;
        const auto addBody = [&bodies](const std::shared_ptr<const ChampionModel::Body>& body) {
            if (body) bodies.push_back(body);
        };
        for (const auto& shape : state.shapes)
            if (const auto shaped = ChampionAssets::Read(shape).model) addBody(shaped->body);
        for (const auto& [away, player] : players) {
            const auto look = LookOf(*player);
            if (const auto model = ChampionAssets::Read(look).model) {
                addBody(model->body);
                addBody(model->weapon);
                if (model->ultimateForm) addBody(model->ultimateForm->body);
            }
            if (const auto mount = ChampionAssets::ReadMount(look, player->mountSkin)) addBody(mount->body);
        }
        FightView::UploadAhead(bodies);

        const auto deployables = s.streams->Deployables().View();
        for (std::size_t i = state.deployables; i < deployables.size(); ++i)
            if (deployables[i].type > 0) add(state.placed, WornDeployable(deployables[i].type, PlayerById(s, PlayerOfSlot(s, deployables[i].owner))));
        state.deployables = deployables.size();

        auto placed = state.placed;
        // What each champion's abilities make and hang on them, so a first use already has its look, and what they
        // show through their own eyes and on the held weapon, read ahead of need.
        std::vector<Effects::Placed> abilityEffects, ownViewEffects;
        for (const ChampionAssets::OverlayMaterials* sheen : {&ShieldSheen, &ControlImmunitySheen}) {
            ChampionAssets::RequestOverlay(sheen->everyone);
            ChampionAssets::RequestOverlay(sheen->enemy);
        }
        for (const auto& [away, player] : players) {
            const auto look = LookOf(*player);
            ChampionAssets::RequestAbilityEffects(look);
            const auto effects = ChampionAssets::ReadAbilityEffects(look);
            if (!effects) continue;
            ChampionAssets::RequestOverlay(effects->ultimateSheen.material);
            for (const int type : effects->deployables)
                add(placed, WornDeployable(type, player));
            for (const auto& list : effects->bySlot)
                for (const auto& effect : list)
                    abilityEffects.push_back(effect.placed);
            for (const auto& list : effects->marks)
                for (const auto& mark : list)
                    abilityEffects.push_back(mark.decal);
            for (const auto& [equip, support] : effects->support) {
                for (const auto& effect : support.effects)
                    abilityEffects.push_back(effect.placed);
                for (const auto& effect : support.firstPerson)
                    ownViewEffects.push_back(effect.effect.placed);
            }
            for (const auto& list : {std::span(effects->alive), std::span(effects->always), std::span(effects->takeHit), std::span(effects->died)})
                for (const auto& effect : list)
                    abilityEffects.push_back(effect.placed);
            abilityEffects.insert(abilityEffects.end(), effects->kill.systems.begin(), effects->kill.systems.end());
            ChampionAssets::RequestOverlay(effects->kill.overlay.everyone);
            if (!state.shapes.empty())
                for (const auto& bursts : effects->polymorphs)
                    for (const auto& systems : {std::span(bursts.begins), std::span(bursts.ends)})
                        abilityEffects.insert(abilityEffects.end(), systems.begin(), systems.end());
            abilityEffects.insert(abilityEffects.end(), {effects->healed, effects->shielded, effects->mounted});
            for (const auto& list : effects->firstPerson)
                for (const auto& effect : list)
                    ownViewEffects.push_back(effect.effect.placed);
            for (const auto& cued : effects->cued)
                abilityEffects.push_back(cued.effect.placed);
            for (const auto& cued : effects->cuedInHand)
                ownViewEffects.push_back(cued.effect.placed);
            for (const auto& effect : effects->held)
                ownViewEffects.push_back(effect.placed);
        }

        const auto pieces = s.streams->Pieces().View();
        for (std::size_t i = state.pieces; i < pieces.size(); ++i)
            if (pieces[i].kind >= static_cast<std::uint8_t>(PieceKind::Pet) && pieces[i].bot > 0) add(state.pets, ChampionAssets::WornPiece{pieces[i].bot, pieces[i].skin});
        state.pieces = pieces.size();

        // In turn: what the picture shows now asks for its own ahead of these.
        constexpr auto InTurn = GameFiles::Priority::Normal;
        Effects::Request(abilityEffects, InTurn);
        // An ability's shot shows for a few seconds at most, as Evie's ice storm, too short to wait for an idle tool to read it.
        if (models) {
            ChampionAssets::RequestAbilityShotStyles(state.abilityShots, InTurn);
            for (const auto spawned = ServerShotsOf(s).all; state.serverShots < spawned->size(); ++state.serverShots) {
                const ServerShot& shot = (*spawned)[state.serverShots];
                if (const Player* owner = PlayerById(s, ids[shot.owner])) StyleOf(shot, *owner);
            }
            const auto projectiles = s.streams->Projectiles().View();
            for (std::size_t i = state.projectiles; i < projectiles.size(); ++i)
                if (const ProjectileRecord& spawn = projectiles[i]; spawn.type == 0 && spawn.player < StreamPlayers && spawn.generic1 > 0) add(state.blasts, std::tuple{spawn.player, spawn.fireMode, spawn.generic1});
            state.projectiles = projectiles.size();
            std::erase_if(state.blasts, [&](const std::tuple<std::uint8_t, std::int32_t, float>& blast) {
                const auto& [shooter, fired, sent] = blast;
                const int modeId = fired & 0xffff, projectile = static_cast<int>(static_cast<std::uint32_t>(fired) >> 16);
                const auto mode = ChampionAssets::ReadFireMode(modeId);
                const Player* player = PlayerById(s, ids[shooter]);
                if (!mode.known || !player) return false;
                if (const float radius = ChangedRadius(modeId, sent)) ChampionAssets::ReadShotStyle(mode.device, mode.mode, LookOf(*player), projectile, radius);
                return true;
            });
        }
        ChampionAssets::RequestDeployables(placed);
        ChampionAssets::RequestPets(state.pets);
        for (const auto& deployable : placed) {
            const auto look = ChampionAssets::ReadDeployable(deployable);
            if (!look) continue;
            for (const auto systems : look->WhileThere()) {
                Effects::Request(systems, InTurn);
                if (look->widenedBy.empty() || systems.empty()) continue;
                for (const auto& [away, player] : players)
                    if (const int slot = slotOf(player->id); slot >= 0) Effects::Request(OverItsArea(systems, *look, s.streams->Of(slot)), InTurn);
            }
            if (look->spots.empty()) continue;
            const auto fires = s.streams->FireSpots().View();
            const auto spread = std::ranges::find_if(fires, [](const FireSpotRecord& spot) { return spot.heat > 0; });
            if (spread == fires.end()) continue;
            for (int heat = 1; heat <= MostFireHeat; ++heat)
                Effects::Request(FireOf(look->spots, spread->radius, heat), InTurn);
        }
        constexpr auto Ahead = GameFiles::Priority::Idle;
        if (models)
            for (const auto& look : looks)
                ChampionAssets::RequestHands(look, Ahead);
        if (!championsRead) return;

        // What looking through someone's eyes needs, so the first look through them has nothing left to read.
        if (models) {
            ChampionAssets::RequestDeviceViews(state.loadoutDevices, Ahead);
            ChampionAssets::RequestStatusLooks(state.statuses, Ahead);
            ChampionAssets::RequestShotStyles(state.weapons, Ahead);
            ChampionAssets::RequestCameraShakes();
            Effects::Request(std::span(&IceShattering(), 1), Ahead);
            Effects::Request(std::span(&PortalBurst(), 1), Ahead);
            Effects::Request(CommonScreenEffects(), Ahead);
            Effects::Request(ownViewEffects, Ahead);
            // A status can be over before what it shows is read, as the leaps of Tiberius's ultimate.
            std::erase_if(state.statusesOn, [&](const std::pair<int, int>& status) {
                const Player* player = PlayerById(s, ids[status.second]);
                const auto effects = player ? ChampionAssets::ReadAbilityEffects(LookOf(*player)) : nullptr;
                if (!effects) return false;
                const auto look = ChampionAssets::ReadStatusLook(status.first, effects->effectSize);
                for (const auto& system : look->systems)
                    Effects::Request(std::span(&system.placed, 1), Ahead);
                Effects::Request(look->onScreen, Ahead);
                return look->known;
            });
        }
        for (const auto& [away, player] : players) {
            const auto look = LookOf(*player);
            const int slot = slotOf(player->id);
            if (slot < 0) continue;
            const auto emotes = s.streams->Of(slot).emotes.View();
            for (std::size_t i = state.emotes[slot]; i < emotes.size(); ++i)
                for (const int item : emotes[i].items)
                    ChampionAssets::RequestEmote(look, item, Ahead);
            state.emotes[slot] = emotes.size();
        }
        for (const auto& deployable : placed)
            if (const auto look = ChampionAssets::ReadDeployable(deployable))
                for (const auto systems : look->AtEnd())
                    Effects::Request(systems, Ahead);
        for (const auto& pet : state.pets) {
            const auto look = ChampionAssets::ReadPet(pet);
            if (!look || !look->champion) continue;
            ChampionAssets::Request(std::array{ChampionAssets::Look{pet.id, pet.skin, 0, {}}});
            for (const auto* materials : {&look->seeThrough, &look->pulsing})
                for (const std::string* material : {&materials->owner, &materials->friendly, &materials->enemy})
                    ChampionAssets::RequestOverlay(*material);
            for (const auto* systems : {&look->gone, &look->blast, &look->shatterTrail})
                Effects::Request(*systems, Ahead);
        }
        for (const auto& [away, player] : players) {
            auto look = LookOf(*player);
            const auto own = ChampionAssets::Read(look).model;
            if (!own) continue;
            // The pawn a champion's ultimate has them possess, as their weapon's skin wears it, with its breath.
            if (own->possessedBot) {
                const ChampionAssets::Look pawn{own->possessedBot, player->weaponSkin, 0, {}};
                ChampionAssets::Request(std::array{pawn});
                ChampionAssets::RequestAbilityEffects(pawn);
            }
            look.inPieces = own->fallsToPieces;
            if (look.inPieces) ChampionAssets::Request(std::array{look});
        }
        ChampionAssets::RequestAbilityShotStyles(state.devices, Ahead);
    }

    namespace {
        bool LeavesRibbonInWorld(const Effects::System& system) {
            return std::any_of(system.emitters.begin(), system.emitters.end(), [](const Effects::Emitter& emitter) { return emitter.kind == Effects::Kind::Ribbon && !emitter.localSpace; });
        }

        // Whether what plays on the first-person weapon is drawn through the hands' own lens: not a ribbon left along the
        // socket's way nor a beam reaching into the world, whose far ends keep to the view's.
        bool OnHandsLens(const Effects::System& system) {
            return !LeavesRibbonInWorld(system) && !ReachesTarget(system);
        }

        // The effects from `from` on, as they play on the picture's first-person weapon: through the hands' own lens.
        void ThroughHandsLens(const FightPicture& picture, std::vector<Effects::Placement>& effects, std::size_t from) {
            constexpr float RadiansPerDegree = 0.017453292f;
            const float handsHalf = std::tan(picture.hands->fieldOfView * RadiansPerDegree / 2);
            if (handsHalf <= 0) return;
            const float lens = std::tan(picture.camera.fieldOfView * RadiansPerDegree / 2) / handsHalf;
            const Effects::Vec3 ahead = AxesOf(picture.camera).ahead;
            for (auto added = effects.begin() + static_cast<std::ptrdiff_t>(from); added != effects.end(); ++added) {
                added->lens = lens;
                added->lensAhead = ahead;
                added->onHands = true;
            }
        }

        // The way of a first-person socket over the last half second and more, for a ribbon it leaves in the world: a melee
        // swing's streak (Grover's fx_axe swing_streak) sweeps with the weapon, where the body's way left it a stub.
        std::shared_ptr<const Effects::Way> SocketSwept(const Snapshot& s, const Player& player, const std::map<int, FightPose::Track>& tracks, const std::string& socket, float clock) {
            constexpr float Step = 1.0f / 60;
            constexpr int CountedEvery = 30;
            const auto now = OwnSocketAtMoment(s, player, tracks, socket, clock, false);
            if (!now) return nullptr;
            const auto last = static_cast<long long>(std::floor(clock / Step));
            auto way = std::make_shared<Effects::Way>();
            way->step = Step;
            way->countedEvery = CountedEvery;
            way->first = (last / CountedEvery - 1) * CountedEvery;
            way->since = clock - Step * static_cast<float>(last);
            way->now = {EffectVector(*now)};
            for (long long step = last; step >= way->first; --step) {
                // Behind the eyes, where nothing of it is seen, it stays where it came out.
                const auto at = OwnSocketAtMoment(s, player, tracks, socket, Step * static_cast<float>(step), true);
                way->stands.push_back(at ? Effects::Stand{EffectVector(*at)} : way->stands.empty() ? way->now : way->stands.back());
            }
            std::reverse(way->stands.begin(), way->stands.end());
            return way;
        }

        // Places effects on the first-person weapon where the picture has it.
        struct WeaponPlacing {
            const Snapshot& s;
            const Player& player;
            const std::map<int, FightPose::Track>& tracks;
            const FightPicture& picture;
            const ChampionAssets::Hands& hands;
            bool mayLoad;
            std::vector<Effects::Placement>& out;
            Carrier carrier{&tracks.at(player.id), static_cast<float>(picture.clock)};

            void operator()(const ChampionAssets::SocketEffect& effect, float age, float activeFor, std::uint32_t seed, float told = 1) {
                const auto loaded = Effects::Read(effect.placed.system);
                if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.placed, 1), GameFiles::Priority::Urgent);
                if (loaded.system && Effects::Over(*loaded.system, age, activeFor)) return;
                const auto socket = hands.sockets.find(effect.socket);
                if (socket == hands.sockets.end()) return;
                Effects::Vec3 facing{1, 0, 0}, up{0, 0, 1};
                const auto at = SocketThroughEyes(picture.camera, hands, picture.hands->fieldOfView, picture.hands->pose, socket->second, &facing, picture.hands->lowered, &up);
                if (!at) return;
                const std::size_t before = out.size();
                AddEffects(std::span(&effect.placed, 1), {EffectVector(*at), facing, up}, age, activeFor, told, seed, Effects::Relation::Owner, out, &carrier);
                if (out.size() == before || !loaded.system) return;
                if (OnHandsLens(*loaded.system)) {
                    ThroughHandsLens(picture, out, before);
                    return;
                }
                if (!LeavesRibbonInWorld(*loaded.system)) return;
                if (const auto way = SocketSwept(s, player, tracks, effect.socket, static_cast<float>(picture.clock)))
                    for (auto added = out.begin() + static_cast<std::ptrdiff_t>(before); added != out.end(); ++added)
                        added->carriedBy = way;
            }
        };

        template<class SeedOf>
        void PlaceHandAbilityEffects(const FightPose::Doings& doings, float clock, WeaponPlacing& place, const SeedOf& seedOf) {
            const FightPicture& picture = place.picture;
            const bool mayLoad = place.mayLoad;
            std::vector<Effects::Placement>& out = place.out;
            if (mayLoad) ChampionAssets::RequestAbilityEffects(picture.hands->look);
            const auto effects = ChampionAssets::ReadAbilityEffects(picture.hands->look);
            if (!effects) return;
            // Each row of a list by the use running at the clock.
            const auto placeList = [&](const std::vector<ChampionAssets::HandAbilityEffect>& list, std::uint8_t equip, const FightPose::SupportUse& use, float fullCharge, std::size_t seedBase) {
                for (std::size_t each = 0; each < list.size(); ++each) {
                    const auto& effect = list[each];
                    const auto span = SpanOf(effect.when, use, fullCharge, clock);
                    if (!span) continue;
                    const auto [since, activeFor] = *span;
                    const auto loaded = Effects::Read(effect.effect.placed.system);
                    if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&effect.effect.placed, 1), GameFiles::Priority::Urgent);
                    if (loaded.system && Effects::Over(*loaded.system, clock - since, activeFor)) continue;
                    if (effect.ofShots && ShotsShow(doings, picture.hands->look, true, equip, use.start, (std::min)(clock, use.end), *effect.ofShots)) continue;
                    const auto seed = seedOf(seedBase + each, since);
                    const float told = equip == ChampionMoves::AbilityEquipSlotOf[1] ? picture.ownShieldLeft : 1;
                    if (!effect.onScreen && !effect.effect.socket.empty()) {
                        place(effect.effect, clock - since, activeFor, seed, told);
                        continue;
                    }
                    // A row with no socket hangs on the first-person model's own origin, which rides the eye.
                    auto [at, forward] = LensPlace(picture.camera);
                    if (!effect.onScreen) {
                        at = EffectVector(FightView::EyeOf(picture.camera));
                        forward = AxesOf(picture.camera).ahead;
                    }
                    const std::size_t before = out.size();
                    AddEffects(std::span(&effect.effect.placed, 1), {at, forward}, clock - since, activeFor, told, seed, Effects::Relation::Owner, out, &place.carrier);
                    for (auto added = out.begin() + static_cast<std::ptrdiff_t>(before); added != out.end(); ++added)
                        added->foreground = effect.onScreen;
                    if (!effect.onScreen && loaded.system && OnHandsLens(*loaded.system)) ThroughHandsLens(picture, out, before);
                }
            };

            for (std::size_t ability = 0; ability < effects->firstPerson.size(); ++ability) {
                const auto& list = effects->firstPerson[ability];
                const auto use = list.empty() ? std::nullopt : FightPose::LatestUse(doings, ability, clock);
                if (!use) continue;
                const float fired = FightPose::FirstFireOf(doings.abilities[ability], *use, clock);
                placeList(list, ChampionMoves::AbilityEquipSlotOf[ability], {use->start, use->end, use->start, fired, fired, fired < FLT_MAX ? fired : -1}, 0, 0x100 + ability * 32);
            }
            for (const auto& [equip, support] : effects->support) {
                const auto use = support.firstPerson.empty() ? std::nullopt : FightPose::SupportUseOf(doings, equip, clock);
                if (use) placeList(support.firstPerson, equip, *use, support.chargeSeconds, 0x300 + equip * 32);
            }
            // Only the server sends these, so they come as late as recorded.
            const auto now = static_cast<float>(picture.clock);
            EachCued(effects->cuedInHand, doings, now, [&](std::size_t each, const FlashRecord& event, float activeFor) {
                const auto& cued = effects->cuedInHand[each];
                auto effect = cued.effect;
                effect.placed.system = CuedSystem(cued.cue, effect.placed.system, event);
                place(effect, now - event.at, activeFor, seedOf(0x600 + each, event.at));
            });
        }

        // What the weapon shows but for its shots' flashes. `plays` are the hands' at this moment.
        void PlaceHandEffects(WeaponPlacing& place, std::span<const FightPose::ClipPlay> plays) {
            const Player& player = place.player;
            const ChampionAssets::Hands& hands = place.hands;
            const double moment = place.picture.clock + ActionsLead(place.s, player.id);
            const auto acting = static_cast<float>(moment);
            const auto seedOf = [&player](std::size_t each, float start) { return static_cast<std::uint32_t>(player.id) * 2654435761u ^ static_cast<std::uint32_t>(start * 1000) ^ static_cast<std::uint32_t>(0x2000 + each); };
            const auto doings = HandDoingsOf(place.s, player.id, moment);
            for (std::size_t each = 0; each < hands.held.size(); ++each) {
                const auto& held = hands.held[each];
                const auto since = HeldShowsSince(held.when, doings, acting, held.ammoShare);
                if (!since) continue;
                // What burns on a thrown blade goes with it.
                const auto socket = hands.sockets.find(held.effect.socket);
                if (socket != hands.sockets.end() && ChampionModel::Hidden(*hands.clips, place.picture.hands->pose, hands.clips->FindJoint(socket->second.joint))) continue;
                place(held.effect, acting - *since, UntilItGoes, seedOf(each, *since));
            }
            PlaceHandAbilityEffects(doings, acting, place, seedOf);
            for (const auto& play : plays) {
                for (std::size_t each = 0; each < hands.clipEffects.size(); ++each) {
                    const auto& effect = hands.clipEffects[each];
                    if (effect.clip != play.clip) continue;
                    EachNotified(play, effect.at, acting, Effects::Read(effect.effect.placed.system).system.get(), [&](float started, float activeFor) { place(effect.effect, acting - started, activeFor, seedOf(each, started)); });
                }
            }
        }

        // The game leaves these where their socket was at the end of the life (TgPawn.PlayPawnDiedFX), not on the falling body.
        void PlaceDeathEffects(const Snapshot& s, const std::map<int, FightPose::Track>& dead, int viewersTeam, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            using FightPose::Death;
            for (const auto& [id, track] : dead) {
                const FightPose::Fall& fall = *track.fall;
                if (fall.death == Death::Executed || fall.death == Death::Eaten) continue;
                const Player& player = KnownPlayer(s, id);
                const bool watched = id == picture.watching;
                const auto age = static_cast<float>(picture.clock - (watched ? 0 : picture.othersEarlier) - fall.killedAt);
                const auto relation = player.team == (viewersTeam >= 0 ? viewersTeam : 0) ? Effects::Relation::Friendly : Effects::Relation::Enemy;
                const float last = std::nextafter(static_cast<float>(fall.killedAt), 0.0f);
                const auto place = [&](const Effects::Placed& placed, std::size_t each, const auto& standOf) {
                    const auto loaded = Effects::Read(placed.system);
                    if (mayLoad && loaded.status == Effects::Status::Loading) Effects::Request(std::span(&placed, 1));
                    if (loaded.system && Effects::Over(*loaded.system, age, Effects::PlaysOut)) return;
                    const auto body = ShownBodyAt(track, last, watched);
                    if (!body) return;
                    const auto seed = static_cast<std::uint32_t>(id) * 2654435761u ^ static_cast<std::uint32_t>(fall.killedAt * 1000) ^ static_cast<std::uint32_t>(0x6000 + each);
                    AddEffects(std::span(&placed, 1), standOf(*body).value_or(Effects::Stand{EffectVector(body->at), Facing(body->yaw, 0)}), age, Effects::PlaysOut, 1, seed, relation, out);
                };

                if (fall.death == Death::Shattered) {
                    place(IceShattering(), 0, [](const FightWalker&) -> std::optional<Effects::Stand> { return std::nullopt; });
                    continue;
                }

                const auto look = LookOf(player);
                if (mayLoad) ChampionAssets::RequestAbilityEffects(look);
                const auto effects = ChampionAssets::ReadAbilityEffects(look);
                const auto model = ChampionAssets::Read(look).model;
                for (std::size_t each = 0; effects && each < effects->died.size(); ++each) {
                    const auto& effect = effects->died[each];
                    place(effect.placed, each, [&](const FightWalker& body) -> std::optional<Effects::Stand> {
                        if (!model) return std::nullopt;
                        const auto& stand = StandInPicture(*model, track, DoingsOfDead(s, track), id, last, body.yaw, body.pitch, nullptr, ActionsLead(s, id));
                        return stand.pose.count ? SocketOnModel(*model, *model->clips, stand.pose, body.at, stand.yaw, effect.onMesh) : std::nullopt;
                    });
                }
            }
        }

        // What a player bursts in where they stand as a polymorph begins and as it ends.
        void PlacePolymorphBursts(const Snapshot& s, const FightPose::Track& track, const Player& player, int viewersTeam, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            constexpr double LongestBurst = 3;
            const bool watched = player.id == picture.watching;
            const double shownAt = picture.clock - (watched ? 0 : picture.othersEarlier);
            const auto change = FightPose::LastPolymorphChange(track, shownAt, LongestBurst);
            // Killed by a polymorph's own bite, nothing is left to burst.
            if (!change || (track.fall && track.fall->death == FightPose::Death::Eaten)) return;
            const float at = change->to ? change->at : std::nextafter(change->at, 0.0f);
            const auto polymorph = FightPose::PolymorphAt(track, at);
            const auto body = ShownBodyAt(track, at, watched);
            if (!polymorph || !body) return;
            const Player* by = PolymorphedBy(s, player, polymorph->began);
            const auto look = LookOf(by ? *by : player);
            if (mayLoad) ChampionAssets::RequestAbilityEffects(look);
            const auto effects = ChampionAssets::ReadAbilityEffects(look);
            if (!effects) return;
            const auto& bursts = change->to ? effects->polymorphs[change->to - 1].begins : effects->polymorphs[change->from - 1].ends;
            if (mayLoad) Effects::Request(bursts);
            const auto seed = static_cast<std::uint32_t>(player.id) * 2654435761u ^ static_cast<std::uint32_t>(change->at * 1000) ^ 0x8000u;
            const auto relation = watched ? Effects::Relation::Owner : player.team == (viewersTeam >= 0 ? viewersTeam : 0) ? Effects::Relation::Friendly : Effects::Relation::Enemy;
            AddEffects(bursts, {EffectVector(body->at), Facing(body->yaw, 0)}, static_cast<float>(shownAt - change->at), Effects::PlaysOut, 1, seed, relation, out);
        }

        // Where a player went into a portal and where they came out of it.
        void PlacePortalBursts(const FightPose::Track& track, const Player& player, int viewersTeam, const FightPicture& picture, bool mayLoad, std::vector<Effects::Placement>& out) {
            constexpr float LongestBurst = 3;
            const bool watched = player.id == picture.watching;
            if (watched && !picture.outsideEyes) return;
            const auto shownAt = static_cast<float>(picture.clock - (watched ? 0 : picture.othersEarlier));
            const auto relation = watched ? Effects::Relation::Owner : player.team == (viewersTeam >= 0 ? viewersTeam : 0) ? Effects::Relation::Friendly : Effects::Relation::Enemy;
            for (const FlashRecord& event : Window(track.flash, shownAt - LongestBurst, shownAt)) {
                if (!LeavesPortal(event, track.slot)) continue;
                const TrackRecord* jump = BeforePortal(track, event.at);
                if (!jump) continue;
                if (mayLoad) Effects::Request(std::span(&PortalBurst(), 1));
                const auto seed = static_cast<std::uint32_t>(player.id) * 2654435761u ^ static_cast<std::uint32_t>(event.at * 1000);
                for (std::uint32_t end = 0; end < 2; ++end)
                    AddEffects(std::span(&PortalBurst(), 1), {{jump[end].x, jump[end].y, jump[end].z}, {0, 0, 1}}, shownAt - event.at, Effects::PlaysOut, 1, seed ^ (0x9000u + end), relation, out);
            }
        }

        struct StealthSight {
            FightView::Stealth look;
            bool hidden = false;
        };

        StealthSight StealthSeenBy(const Snapshot& s, const Player& player, const Player* eyes, int viewersTeam, const Position& eye, const Position& at, double clock) {
            constexpr std::uint8_t Pulsed = 1; // STEALTH_TYPE_PULSED.
            constexpr float UnitsPerFoot = 16, LeastVisible = 0.25f;
            const auto now = static_cast<float>(clock);
            const PlayerStreams* streams = s.StreamsOf(player.id);
            const PlayerStateRecord* state = streams ? LastAt(streams->state.View(), now) : nullptr;
            if (!state || !state->stealth) return {};
            const SightRecord* theirSight = LastAt(streams->sight.View(), now);
            const PlayerStreams* eyeStreams = eyes ? s.StreamsOf(eyes->id) : nullptr;
            const SightRecord* eyeSight = eyeStreams ? LastAt(eyeStreams->sight.View(), now) : nullptr;
            const MarksRecord* marks = LastAt(streams->marks.View(), now);
            const int eyeSlot = eyes ? SlotOfPlayer(s, eyes->id) : -1;
            const bool instigatorSees = marks && eyeSlot >= 0 && eyeSlot < static_cast<int>(StreamPlayers) && (marks->seenThroughStealth >> eyeSlot & 1u);
            const bool own = eyes && eyes->id == player.id;
            if (!own && ((theirSight && (theirSight->flags & SightVisibleThroughStealth)) || (eyeSight && (eyeSight->flags & SightSeesThroughStealth)) || instigatorSees)) return {};
            const bool pulsed = state->stealth == Pulsed;
            const bool enemy = viewersTeam >= 0 && player.team != viewersTeam;
            if (!enemy) return {{FightView::StealthLook::Friend, now, pulsed}};
            if (!eyes || pulsed) return {{FightView::StealthLook::Enemy, now, pulsed}};
            const float reveal = eyeSight ? eyeSight->softRevealFeet * UnitsPerFoot : 0;
            const auto distance = static_cast<float>(std::hypot(at.x - eye.x, at.y - eye.y, at.z - eye.z));
            if (distance >= reveal) return {{}, true};
            return {{FightView::StealthLook::Enemy, now, pulsed, LeastVisible + (1 - LeastVisible) * (reveal - distance) / reveal}};
        }

        FightPose::ViewShake ShakeOfEyes(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, int watching, double clock, bool outsideEyes, bool mayLoad) {
            constexpr float FullShakeDamage = 12000, Weakest = 0.25f, AxeHitsFresh = 10;
            constexpr std::uint8_t WeaponEquip = 1, UltimateEquip = 2, FEquip = 4, FireCode = 0x03, Generic1Code = 0x50;
            FightPose::ViewShake shake;
            const auto own = tracks.find(watching);
            if (own == tracks.end()) return shake;
            shake.roll = FightPose::StrafeTilt(own->second, clock);
            if (mayLoad) ChampionAssets::RequestCameraShakes();
            const auto shakes = ChampionAssets::ReadCameraShakes();
            if (!shakes || !s.streams) return shake;
            auto doings = DoingsOf(s, watching);
            doings.lead = static_cast<float>(ActionsLead(s, watching));
            // TgPawn.Landed: only on foot.
            if (!FightPose::MountedSince(own->second, clock)) FightPose::AddFalls(*shakes, own->second, doings, clock, !outsideEyes, shake);
            const int slot = SlotOfPlayer(s, watching);
            const auto combat = s.streams->Combat().View();
            float longest = (std::max)({shakes->axeFirstHit.duration, shakes->axeHit.duration, shakes->shatterfall.duration, shakes->ownShatterfall.duration, shakes->revive.duration});
            for (const auto& hit : shakes->hits)
                longest = (std::max)(longest, hit.duration);
            const auto now = static_cast<float>(clock);
            const auto isTerminus = [&s](int player) {
                const Player* found = PlayerById(s, player);
                return found && found->champion == "Terminus";
            };

            // His axe is whatever his weapon's shots are.
            const auto axeHit = [&](const CombatRecord& record) {
                const PlayerStreams* streams = isTerminus(PlayerOfSlot(s, record.source)) ? s.StreamsOf(PlayerOfSlot(s, record.source)) : nullptr;
                if (!streams) return false;
                const auto shots = Window(streams->shots.View(), record.at - 2, record.at);
                return std::any_of(shots.begin(), shots.end(), [&](const ShotRecord& shot) { return shot.slot == WeaponEquip && shot.device == record.device; });
            };

            for (const CombatRecord& record : Window(combat, now - longest, now)) {
                if (record.target != slot) continue;
                const auto seed = SeedOfHit(combat, record);
                if (HitCode(record) && axeHit(record)) {
                    const auto before = Window(combat, record.at - AxeHitsFresh, std::nextafter(record.at, -FLT_MAX));
                    const bool fresh = std::none_of(before.begin(), before.end(), [&](const CombatRecord& other) { return HitCode(other) && other.source == record.source && other.target == record.target && other.device == record.device; });
                    FightPose::AddShake(fresh ? shakes->axeFirstHit : shakes->axeHit, now - record.at, 1, seed ^ 0x4100u, shake);
                }
                const auto side = HitSideOf(s, tracks, slot, record);
                if (!side) continue;
                const float scale = std::clamp(record.amount / FullShakeDamage, Weakest, 1.0f);
                FightPose::AddShake(shakes->hits[static_cast<std::size_t>(*side)], now - record.at, scale, seed, shake);
            }
            const auto flashes = s.streams->Flash().View();
            for (const FlashRecord& event : Window(flashes, now - longest, now)) {
                const int player = PlayerOfSlot(s, event.player);
                if (!isTerminus(player)) continue;
                const auto seed = static_cast<std::uint32_t>(&event - flashes.data());
                if (player == watching && event.slot == UltimateEquip && event.code == FireCode) FightPose::AddShake(shakes->revive, now - event.at, 1, seed, shake);
                if (event.slot != FEquip || event.code != Generic1Code) continue;
                const auto his = tracks.find(player);
                const TrackRecord* slam = his == tracks.end() ? nullptr : FightPose::PointAt(his->second, event.at);
                const TrackRecord* eye = FightPose::PointAt(own->second, event.at);
                if (!slam || !eye) continue;
                const auto& felt = player == watching ? shakes->ownShatterfall : shakes->shatterfall;
                const float distance = std::hypot(slam->x - eye->x, slam->y - eye->y, slam->z - eye->z);
                FightPose::AddShake(felt, now - event.at, FightPose::RadialShare(felt, distance), seed, shake);
            }
            return shake;
        }

        // As the engine's camera modifiers do, whatever the player's own camera looks from.
        void Shake(FightView::Camera& camera, const FightPose::ViewShake& shake) {
            FightView::Turn(camera, shake.yaw, shake.pitch, shake.roll);
            camera.fieldOfView += shake.fieldOfView;
        }

        // A share of the way a view turns from one look to another, as the game turns it: as quaternions, the shorter way round.
        void TurnToward(FightView::Camera& camera, const Position& at, double share) {
            using Quaternion = std::array<double, 4>;
            const auto turned = [](double yaw, double pitch) { return Quaternion{std::sin(yaw / 2) * std::sin(pitch / 2), -std::cos(yaw / 2) * std::sin(pitch / 2), std::sin(yaw / 2) * std::cos(pitch / 2), std::cos(yaw / 2) * std::cos(pitch / 2)}; };
            const Position eye = FightView::EyeOf(camera);
            // Closer than this to straight above or below, the recorded places are too coarse to tell which way it lies.
            constexpr double LeastAside = 32;
            const double x = at.x - eye.x, y = at.y - eye.y, z = at.z - eye.z, aside = std::hypot(x, y);
            const Quaternion from = turned(camera.yaw, camera.pitch), to = turned(aside < LeastAside ? camera.yaw : std::atan2(y, x), std::atan2(z, aside));
            const double cosine = std::inner_product(from.begin(), from.end(), to.begin(), 0.0);
            const double angle = std::acos((std::min)(std::abs(cosine), 1.0));
            if (angle < 1e-4) return;
            const double kept = std::sin((1 - share) * angle), gone = std::copysign(std::sin(share * angle), cosine);
            Quaternion between;
            for (std::size_t part = 0; part < between.size(); ++part)
                between[part] = (kept * from[part] + gone * to[part]) / std::sin(angle);
            const auto [i, j, k, w] = between;
            const double yaw = std::atan2(2 * (i * j + w * k), 1 - 2 * (j * j + k * k)), pitch = std::asin(std::clamp(2 * (i * k - w * j), -1.0, 1.0));
            constexpr double Degrees = 180 / std::numbers::pi;
            FightView::Turn(camera, static_cast<float>((yaw - camera.yaw) * Degrees), static_cast<float>((pitch - camera.pitch) * Degrees), 0);
        }

        // How the hands move their player's view, and the plays they do it by, which their effects go by as well.
        struct HandMoves {
            std::vector<FightPose::ClipPlay> plays;
            RecoilTurn kick;
            FightPose::PostureView posture;
        };

        HandMoves HandMovesAt(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& player, double clock) {
            HandMoves moves;
            const auto seen = ChampionAssets::ReadHands({player.profile, player.skin, player.weaponSkin, player.champion}).hands;
            const auto track = tracks.find(player.id);
            if (!seen || track == tracks.end()) return moves;
            const double acting = clock + ActionsLead(s, player.id);
            const FightPose::Doings doings = HandDoingsOf(s, player.id, acting);
            if (!seen->kicks.empty() || !seen->clipEffects.empty()) moves.plays = FightPose::HandPlays(*seen, track->second, doings, acting);
            moves.kick = FightPose::KickAt(*seen, moves.plays, acting);
            moves.posture = FightPose::PostureViewAt(*seen, track->second, doings, clock);
            return moves;
        }

        // The recoil records are as their game applied them, so at the clock; the hands' own kicks follow their doings.
        void AddRecoil(const Snapshot& s, const Player& player, double clock, const HandMoves& hands, FightEyes& eyes) {
            if (const PlayerStreams* streams = s.StreamsOf(player.id)) {
                const RecoilTurn kick = RecoilAt(streams->recoils.View(), static_cast<float>(clock));
                eyes.pitch += kick.pitch;
                eyes.yaw += kick.yaw;
            }
            eyes.pitch += hands.kick.pitch + hands.posture.pitch;
            eyes.yaw += hands.kick.yaw + hands.posture.yaw;
            const double yaw = eyes.yaw * std::numbers::pi / 180, pitch = eyes.pitch * std::numbers::pi / 180;
            const auto [ahead, right, up] = hands.posture.move;
            eyes.at.x += ahead * std::cos(pitch) * std::cos(yaw) - right * std::sin(yaw) - up * std::sin(pitch) * std::cos(yaw);
            eyes.at.y += ahead * std::cos(pitch) * std::sin(yaw) + right * std::cos(yaw) - up * std::sin(pitch) * std::sin(yaw);
            eyes.at.z += ahead * std::sin(pitch) + up * std::cos(pitch);
        }

        // What a living player looks through, before anything shakes it.
        struct LivingView {
            FightView::Camera camera;
            FightEyes eyes;
            bool outside = false, lensShown = false, mounted = false;
            // Their own pawn, by TgPlayerCamera.CheckPenetration, while the camera module's fZoomFactorInterp is under a half.
            bool ownHidden = false;
            std::vector<HeldOut> heldOut;
        };

        // `handMoves` is asked for once all that goes without them is done.
        LivingView LivingViewAt(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& player, double clock, bool mayLoad, const std::function<HandMoves()>& handMoves) {
            const auto& track = tracks.at(player.id);
            const double acting = clock + ActionsLead(s, player.id);
            auto doings = DoingsOf(s, player.id);
            doings.lead = static_cast<float>(acting - clock);
            LivingView view{.eyes = EyesAt(tracks, player, clock).value_or(FightEyes{})};
            const ViewWhileFiring firing = WhileFiringAt(s, player, acting, mayLoad);
            // On a pawn they possess, or just off it while the camera comes back in.
            constexpr double CameraMoveSeconds = CameraMoveSteps / 60.0;
            const auto possessed = PossessedAt(player, track, clock), wasPossessed = possessed ? std::nullopt : PossessedAt(player, track, clock - CameraMoveSeconds);
            auto& heldOut = view.heldOut;
            // TgPawn_ImaniAvatar.ShouldBeFirstPersonThisTick is never true.
            if (const auto& nearPawn = possessed ? possessed : wasPossessed) {
                const auto [from, until] = nearPawn->Times(track);
                heldOut.push_back({from, until});
            }
            if (const auto feigned = LastFeignedDeath(s, player.id, clock)) {
                constexpr float Distance = 1.5f; // As far as his ultimate then holds it.
                const double lead = acting - clock;
                heldOut.push_back({static_cast<float>(feigned->killedAt + lead), static_cast<float>(feigned->endsAt + lead), Distance});
            }
            if (const PlayerStreams* streams = s.StreamsOf(player.id)) AddForcedThirdPerson(s, doings.slot, *streams, static_cast<float>(clock), static_cast<float>(acting - clock), mayLoad, heldOut);
            const CameraOut out = CameraOutAt(&track, doings, acting, mayLoad, heldOut);
            view.outside = out.zoom > 0;
            view.lensShown = out.now == Outside::No;
            AddRecoil(s, player, clock, handMoves(), view.eyes);
            view.eyes.at.z += firing.eyeShift;
            TrailPawn(s, player, track, clock, view.eyes, (std::max)(0.0f, 1 - out.zoom));
            const TrackRecord* point = FightPose::PointAt(track, clock);
            view.mounted = point && ((point->flags >> TrackPostureShift) & TrackPostureMask) == TrackPostureMounted;
            const auto pawn = possessed ? PawnStandAt(s, player, track, *possessed, clock) : std::nullopt;
            if (const auto onPawn = pawn ? PawnCamera(s, player, *pawn, clock) : std::nullopt) {
                view.camera = *onPawn;
                view.outside = true;
            } else if (view.outside) {
                const auto mount = ChampionAssets::ReadMount(LookOf(player), player.mountSkin);
                const OutOfEyes behind = BehindEyes(s, player, clock, view.eyes, out, mount.get(), MountOffsetShare(doings.states, static_cast<float>(clock)));
                view.camera = behind.camera;
                view.ownHidden = behind.zoom < 0.5f;
            } else {
                view.camera = FightView::ThroughEyes(view.eyes.at, view.eyes.yaw, view.eyes.pitch);
                view.camera.fieldOfView += firing.fieldOfView;
            }
            return view;
        }

        // Whom a dead player watches from a moment on, until that teammate dies too. The game's server takes the first of the
        // living pawns it lists (TgPlayerController.StartWatchOthers), in an order that isn't recorded.
        const Player* TeammateWatched(const Snapshot& s, const Player& player, double from, double clock) {
            const Player* watched = nullptr;
            for (double at = from; at <= clock;) {
                const Player* next = nullptr;
                const Life* theirs = nullptr;
                for (const auto& [id, mate] : s.players) {
                    if (mate.team != player.team || id == player.id) continue;
                    const auto life = std::ranges::find_if(mate.lives, [at](const Life& each) { return each.end > at; });
                    if (life == mate.lives.end() || (next && (std::max)(life->start, at) >= (std::max)(theirs->start, at))) continue;
                    next = &mate;
                    theirs = &*life;
                }
                if (!next || theirs->start > clock) break;
                watched = next;
                at = theirs->end;
            }
            return watched;
        }

        // Where the killer's summon stands, as Io's Luna, if it was that which killed the player: the game counts the pawn that
        // struck as the killer (TgPawn.Died).
        std::optional<Position> KillingSummonAt(const Snapshot& s, int player, int killer, double diedAt, double clock) {
            constexpr double HitWithin = 0.25;
            constexpr float LongestStep = 0.75f;
            if (!s.streams) return std::nullopt;
            const int target = SlotOfPlayer(s, player), source = SlotOfPlayer(s, killer);
            const auto hits = Window(s.streams->Combat().View(), static_cast<float>(diedAt - HitWithin), static_cast<float>(diedAt + HitWithin));
            const auto last = std::find_if(hits.rbegin(), hits.rend(), [&](const CombatRecord& hit) { return HitCode(hit) && hit.target == target && hit.source == source; });
            const int bot = last == hits.rend() ? 0 : SummonOf(*last);
            if (!bot) return std::nullopt;
            const auto pieces = s.streams->Pieces().View();
            const auto frame = PieceFrameAt(pieces, static_cast<float>(clock)), after = PieceFrameAfter(pieces, frame);
            const auto theirs = [&](const PieceRecord& piece) { return piece.kind >= static_cast<std::uint8_t>(PieceKind::Pet) && piece.bot == bot && piece.owner == source && !(piece.flags & PieceDead); };
            const auto now = std::ranges::find_if(frame, theirs), next = std::ranges::find_if(after, theirs);
            if (now == frame.end()) return std::nullopt;
            Position at{now->x, now->y, now->z};
            if (next != after.end() && next->at - now->at <= LongestStep) {
                const double share = (clock - now->at) / (next->at - now->at);
                at = {at.x + (next->x - at.x) * share, at.y + (next->y - at.y) * share, at.z + (next->z - at.z) * share};
            }
            return at;
        }

        // Whoever falls off the map, a body nobody killed, gets their own card.
        std::optional<FightPicture::DeathScreen> DeathScreenAt(const Snapshot& s, const Player& player, double clock, bool dead, bool hasBody) {
            constexpr double ComesIn = 0.05, TopComesIn = 0.5, GoesOut = 0.25;
            const auto life = std::find_if(player.lives.rbegin(), player.lives.rend(), [clock](const Life& each) { return each.end <= clock; });
            if (life == player.lives.rend()) return std::nullopt;
            if (!dead) {
                const double since = life == player.lives.rbegin() ? GoesOut : clock - std::prev(life)->start;
                if (since < 0 || since >= GoesOut) return std::nullopt;
                return FightPicture::DeathScreen{static_cast<float>(1 - since / GoesOut), 1, 0, 0};
            }

            const double since = clock - life->end;
            const float respawnIn = RespawnIn(s, player, clock);
            return FightPicture::DeathScreen{static_cast<float>((std::min)(since / ComesIn, 1.0)), Playback::EaseOut(static_cast<float>((std::min)(since / TopComesIn, 1.0))), respawnIn < 0 ? -1 : static_cast<int>(respawnIn), !life->killer && hasBody ? player.id : life->killer};
        }

        // Through dead eyes (TgPlayerController's state Dead). The camera stays where the kill left it and turns to the killer,
        // then goes behind a teammate (TgCameraModule_Dead), whom this returns. Off the edge of the map it stays for good
        // (TgCameraModule_FallOutOfWorld): it turns after the player's own fall first, then to the teammate.
        // `takeFound` fills the picture's walkers and `dead`.
        const Player* TakeDeadView(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const std::map<int, FightPose::Track>& dead, const Player& player, double clock, bool mayLoad, const std::function<void()>& takeFound, FightPicture& picture) {
            constexpr double OnKiller = 5;
            constexpr double TurnSeconds = 0.6;
            constexpr double GreySeconds = 0.1;
            constexpr double BehindMate = 150;
            constexpr double TypicalHalfHeight = 68;
            constexpr float Grey = 0.65f;

            const auto life = std::find_if(player.lives.rbegin(), player.lives.rend(), [clock](const Life& each) { return each.end <= clock; });
            const double diedAt = life == player.lives.rend() ? clock : life->end, since = clock - diedAt;
            const int killer = life == player.lives.rend() || life->killer == player.id ? 0 : life->killer;
            const auto placeOf = [&](int id) {
                const auto walker = picture.walkers.find(id);
                if (walker != picture.walkers.end()) return std::optional(walker->second);
                const auto body = dead.find(id);
                return body == dead.end() ? std::nullopt : BodyAt(body->second, static_cast<float>(clock - picture.othersEarlier));
            };
            const Player* mate = since < OnKiller ? nullptr : TeammateWatched(s, player, diedAt + OnKiller, clock);
            const auto lastView = [&] { return LivingViewAt(s, tracks, player, diedAt, mayLoad, [&] { return HandMovesAt(s, tracks, player, diedAt); }); };
            std::optional<LivingView> view;
            // Beside the crew, which finds the others.
            if (!mate) view = lastView();
            takeFound();
            const auto mateAt = mate ? placeOf(mate->id) : std::nullopt;
            const bool offMap = !killer && dead.contains(player.id);
            if (mateAt && !offMap) {
                const auto model = ChampionAssets::Read(LookOf(*mate)).model;
                const double halfHeight = model && model->halfHeight > 0 ? model->halfHeight : TypicalHalfHeight;
                const Position over{mateAt->at.x, mateAt->at.y, mateAt->at.z + halfHeight / 2 - ChampionAssets::MeshBelowCylinder};
                picture.camera = CameraFrom(s, *mate, clock, mateAt->at, over, mateAt->yaw, 0, {-BehindMate * (model ? model->scale : 1), 0, 0});
            } else {
                if (!view) view = lastView();
                picture.camera = view->camera;
                picture.heldOut = std::move(view->heldOut);
                picture.camera.fieldOfView = FightView::GameFieldOfView;
                const Position eye = FightView::EyeOf(picture.camera);
                const auto& track = tracks.at(player.id);
                if (mateAt) {
                    TurnToward(picture.camera, mateAt->at, 1);
                } else if (track.own && !track.aims.empty() && track.aims.front().at <= diedAt) {
                    // The game turns the player's controller along, whose turns the recording player's aims are.
                    const auto turned = FightAim::KeptAt(track, clock);
                    picture.camera = FightView::ThroughEyes(eye, turned->yaw, turned->pitch);
                } else {
                    const auto summonAt = killer ? KillingSummonAt(s, player.id, killer, diedAt, clock - picture.othersEarlier) : std::nullopt;
                    const auto body = placeOf(killer ? killer : player.id);
                    const double left = 1 - (std::min)(since / TurnSeconds, 1.0);
                    if (summonAt || body) TurnToward(picture.camera, summonAt ? *summonAt : body->at, 1 - left * left);
                }
            }
            picture.camera.desaturation = Grey * static_cast<float>((std::min)(since / GreySeconds, 1.0));
            return mateAt ? mate : nullptr;
        }

        // Whether a box around the camera meets a cylinder the pawn collides as (TgPlayerCamera.CheckPenetration): its own or,
        // while it rides, its mount's.
        bool PenetratedBy(const Position& eye, double boxHalf, const Position& body, const ChampionAssets::Model* model, const ChampionAssets::Mount* mount) {
            constexpr double Radius = 35;
            constexpr double HalfHeight = 68;
            constexpr double MountedUp = 24;
            const double x = (std::max)(std::abs(eye.x - body.x) - boxHalf, 0.0);
            const double y = (std::max)(std::abs(eye.y - body.y) - boxHalf, 0.0);
            const double aside = std::hypot(x, y), above = eye.z - body.z;
            const double radius = model && model->radius > 0 ? model->radius : Radius;
            const double halfHeight = model && model->halfHeight > 0 ? model->halfHeight : HalfHeight;
            if (aside <= radius && std::abs(above) < halfHeight + boxHalf) return true;
            return mount && aside <= mount->hitRadius && std::abs(above - MountedUp) < mount->hitHalfHeight + boxHalf;
        }

        // How far the eyes are from their place on the pawn while it walks: they follow its height at 15 a second only
        // (TgPawn.m_bUpdateEyeHeight), so stairs and slopes reach the view late. Falls, dashes and teleports take them along.
        double EyesTrailing(const FightPose::Track& track, double clock) {
            constexpr double Rate = 15, LookBack = 0.4, FastestWalk = 1500, CollisionHeight = 70;
            constexpr std::uint32_t OffFoot = TrackFalling | TrackPhysicsMask << TrackPhysicsShift;
            // Yagorath, whose class turns it off (m_bShouldSmoothEyeHeight).
            if (track.eyeHeight >= CollisionHeight) return 0;

            double trailing = 0;
            for (const TrackRecord& from : Window(track.points, static_cast<float>(clock - LookBack), static_cast<float>(clock))) {
                if (&from == &track.points.back()) break;
                const TrackRecord& to = (&from)[1];
                const double seconds = to.at - from.at;
                if (seconds <= 0 || (from.flags | to.flags) & OffFoot || std::hypot(to.x - from.x, to.y - from.y, to.z - from.z) > FastestWalk * seconds) continue;
                const auto left = [clock](double at) { return std::exp(Rate * ((std::min)(at, clock) - clock)); };
                trailing -= (to.z - from.z) / seconds / Rate * (left(to.at) - left(from.at));
            }
            return std::clamp<double>(trailing, -track.eyeHeight, CollisionHeight - track.eyeHeight);
        }

        // A pawn's way on from a point, or back from it, at the speed it has there.
        struct Flight {
            double start = 0;
            Math::Vec3 from;
            Math::Vec3 speed;
            float gravity = 0;

            Math::Vec3 At(double time) const {
                const auto seconds = static_cast<float>(time - start);
                return from + speed * seconds - Math::Vec3{0, 0, gravity * seconds * seconds / 2};
            }
        };

        // The server threw the recording player, as their own bomb does. Their game hears of it a round trip later: until then
        // they go on as before, then they are at once where the throw has taken them.
        struct ServerThrow {
            Flight before;
            Flight after;
            double heard = 0;

            Math::Vec3 At(double time) const {
                return (time <= heard ? before : after).At(time);
            }
        };

        // When a hit that throws whoever it hits, as Cassie's Disengage, reached the player of a slot between two moments.
        std::optional<double> ThrowingHit(const Snapshot& s, int slot, double from, double to) {
            for (const CombatRecord& hit : Window(s.streams->Combat().View(), static_cast<float>(from), static_cast<float>(to))) {
                if (hit.target != slot || !HitCode(hit)) continue;
                const int device = hit.device;
                const auto view = ChampionAssets::ReadDeviceView(device);
                if (!view->known) ChampionAssets::RequestDeviceViews({&device, 1});
                if (view->throws) return hit.at;
            }
            return std::nullopt;
        }

        // The throw between a point and the next. What a player's own game does to them happens between the two, but a throw
        // was longer ago: the ways before and after it meet well before the first of them, or a hit that throws arrived
        // about a round trip after they meet.
        std::optional<ServerThrow> ThrowAfter(const Snapshot& s, int slot, const FightPose::Track& track, std::size_t point, double lead) {
            // A jump gives 425 units a second, Maeve's in the air 600.
            constexpr float LeastThrow = 700, LeastByHit = 400, MostApart = 25, Gravity = 1500;
            constexpr double LeastBefore = 0.03, SearchStep = 1.0 / 240, ServerTick = 1.0 / 24;
            constexpr std::uint32_t Acting = TrackActiveUltimate | TrackActiveQ | TrackActiveF | TrackActiveAlt;
            const auto& points = track.points;
            if (point == 0 || point + 2 >= points.size()) return std::nullopt;
            for (std::size_t at = point - 1; at <= point + 2; ++at) {
                if ((points[at].flags >> TrackPhysicsShift) & TrackPhysicsMask) return std::nullopt;
                if (at >= point && (points[at].at <= points[at - 1].at || points[at].at - points[at - 1].at > LongestTrackGap)) return std::nullopt;
            }
            // An ability still in use moves them itself, as Lian's dash does.
            if ((points[point + 1].flags | points[point + 2].flags) & Acting) return std::nullopt;

            const auto wayFrom = [&](std::size_t at, std::size_t beside) {
                const auto placeOf = [&](std::size_t index) { return Math::Vec3{points[index].x, points[index].y, points[index].z}; };
                const float seconds = points[at].at - points[beside].at;
                Flight way{points[at].at, placeOf(at), (placeOf(at) - placeOf(beside)) * (1 / seconds), points[at].flags & TrackFalling ? Gravity : 0};
                way.speed.z -= way.gravity * seconds / 2;
                return way;
            };
            ServerThrow thrown{wayFrom(point, point - 1), wayFrom(point + 1, point + 2)};
            const Flight &before = thrown.before, &after = thrown.after;
            const Math::Vec3 went = before.speed - Math::Vec3{0, 0, before.gravity * static_cast<float>(after.start - before.start)};
            const float push = Math::Distance(went, after.speed);
            if (push < LeastByHit || JumpOf(track, points[point], points[point + 1])) return std::nullopt;

            double met = after.start;
            float apart = FLT_MAX;
            for (double time = before.start - lead - 2 * ServerTick; time < after.start; time += SearchStep) {
                const float distance = Math::Distance(before.At(time), after.At(time));
                if (distance >= apart) continue;
                apart = distance;
                met = time;
            }
            if (apart > MostApart) return std::nullopt;
            // The server's answer goes out at its next tick.
            thrown.heard = met + lead + ServerTick;
            const bool slows = Math::Length(after.speed) < Math::Length(went);
            // One between the points that only slows them is a landing.
            const auto hit = after.gravity > 0 && !(slows && met > before.start) ? ThrowingHit(s, slot, met + lead - ServerTick / 2, thrown.heard) : std::nullopt;
            if (!hit && (push < LeastThrow || slows || met > before.start - LeastBefore)) return std::nullopt;
            if (hit) thrown.heard = (std::min)(thrown.heard, *hit + ServerTick);
            thrown.heard = std::clamp(thrown.heard, before.start, after.start);
            return thrown;
        }

        // How far the recording player's eyes are from their pawn after a throw: their view doesn't step with it but eases
        // there (TgCameraModule_ThirdPerson.SmoothServerCorrection and its CorrectionSmoothing).
        Math::Vec3 EyesAfterThrows(const Snapshot& s, int slot, const FightPose::Track& track, double lead, double clock) {
            constexpr double LongestEasing = 1.6, Tick = 1.0 / 60;
            constexpr float SlowestBase = 16, FastestBase = 320, BasePerUnit = 0.0008f;
            constexpr float LeastTimes = 0.5f, MostTimes = 12, TimesPerUnit = 0.005f;
            std::vector<ServerThrow> throws;
            const auto& points = track.points;
            const auto first = std::upper_bound(points.begin(), points.end(), clock - LongestEasing, [](double time, const TrackRecord& point) { return time < point.at; });
            for (std::size_t point = first == points.begin() ? 0 : static_cast<std::size_t>(first - points.begin()) - 1; point < points.size() && points[point].at <= clock; ++point)
                if (const auto thrown = ThrowAfter(s, slot, track, point, lead)) throws.push_back(*thrown);
            if (throws.empty()) return {};

            const auto shownAt = [&](double time) {
                const auto place = FightAim::PlaceAt(points, time).value_or(Position{});
                return Math::Vec3{static_cast<float>(place.x), static_cast<float>(place.y), static_cast<float>(place.z)};
            };
            const auto pawnAt = [&](double time) {
                const auto thrown = std::ranges::find_if(throws, [time](const ServerThrow& each) { return time > each.before.start && time < each.after.start; });
                return thrown == throws.end() ? shownAt(time) : thrown->At(time);
            };
            // What the pawn comes back toward the eyes by, on one axis, they needn't go.
            const auto met = [](float left, float moved) { return left * moved >= 0 ? left : std::abs(moved) > std::abs(left) ? 0.0f : left + moved; };

            Math::Vec3 left;
            Math::Vec3 average;
            Math::Vec3 last = pawnAt(throws.front().heard);
            auto next = throws.begin();
            for (double time = throws.front().heard; time < clock;) {
                const double now = (std::min)(time + Tick, clock);
                for (; next != throws.end() && next->heard < now; ++next)
                    left = left + next->after.At(next->heard) - next->before.At(next->heard);
                const Math::Vec3 pawn = pawnAt(now), moved = pawn - last;
                left = {met(left.x, moved.x), met(left.y, moved.y), met(left.z, moved.z)};
                const auto seconds = static_cast<float>(now - time);
                average = Math::Lerp(average, left, seconds);
                const float distance = Math::Length(left);
                const float speed = std::lerp(SlowestBase, FastestBase, distance * BasePerUnit) * std::lerp(LeastTimes, MostTimes, Math::Length(average) * TimesPerUnit);
                left = left - Math::Normalized(left, {}) * (std::min)(speed * seconds, distance);
                last = pawn;
                time = now;
            }
            return pawnAt(clock) - left - shownAt(clock);
        }

        // For a recording without pings: the shift of a player's opponents' points that puts their hits on a moving
        // opponent's body, 0.09 s without enough such hits.
        double HitsEarlier(const Snapshot& s, const Player& shooter, std::span<const ShotRecord> shots) {
            constexpr double Typical = 0.09, Earliest = 0.25, Latest = -0.05, Step = 0.01;
            constexpr double Across = 45, Up = 90, NearEnough = 600, Moving = 80;
            constexpr std::size_t FewestHits = 12;
            const auto ids = s.streams->PlayerIds();
            std::vector<std::span<const TrackRecord>> opponents;
            for (std::size_t slot = 0; slot < ids.size(); ++slot)
                if (const Player* other = PlayerById(s, ids[slot]); other && other->team != shooter.team) opponents.push_back(s.streams->Of(static_cast<int>(slot)).tracks.View());

            std::vector<double> shifts;
            for (const ShotRecord& shot : shots) {
                if (shot.slot > 1 || !(shot.flags & ShotClientEnd)) continue;
                for (const auto points : opponents) {
                    const auto now = FightAim::PlaceAt(points, shot.at);
                    if (!now || std::hypot(shot.x - now->x, shot.y - now->y) > NearEnough) continue;
                    const auto first = FightAim::PlaceAt(points, shot.at - Earliest), last = FightAim::PlaceAt(points, shot.at - Latest);
                    if (!first || !last || std::hypot(first->x - last->x, first->y - last->y) < Moving) continue;
                    double closest = Across, best = 0;
                    bool onBody = false;
                    for (double shift = Latest; shift <= Earliest + Step / 2; shift += Step) {
                        const auto body = FightAim::PlaceAt(points, shot.at - shift);
                        if (!body || std::abs(shot.z - body->z) > Up) continue;
                        const double off = std::hypot(shot.x - body->x, shot.y - body->y);
                        if (off > closest) continue;
                        closest = off;
                        best = shift;
                        onBody = true;
                    }
                    if (onBody) shifts.push_back(best);
                }
            }

            if (shifts.size() < FewestHits) return Typical;
            const auto middle = shifts.begin() + static_cast<std::ptrdiff_t>(shifts.size() / 2);
            std::nth_element(shifts.begin(), middle, shifts.end());
            return std::clamp(*middle, 0.0, Earliest);
        }

        // How much earlier than this recording a player's game showed everyone else: their ping, and what the server's
        // tick and both games add. On 340 players of 120 recordings the shift that put their hits on a moving opponent's
        // body was their ping + 0.044 s, within 0.016 s in the middle, while one player's own hits spread 0.13 s and
        // pellet weapons give none to measure. The recording player's own shots are stamped late instead, their aim is
        // exact, and what they saw is what was recorded, so theirs is none.
        double SeenEarlier(const Snapshot& s, const Player& shooter) {
            constexpr double BesidesPing = 0.044;
            constexpr std::size_t MostKept = 64;
            using Key = std::pair<const void*, int>;
            static std::map<Key, double> kept;
            if (shooter.local || !s.streams) return 0;
            const Key key{s.streams.get(), shooter.id};
            if (const auto known = kept.find(key); known != kept.end()) return known->second;

            const PlayerStreams* streams = s.StreamsOf(shooter.id);
            if (!streams) return 0;
            const double ping = PingSeconds(streams->scores.View());
            const double earlier = ping > 0 ? ping + BesidesPing : HitsEarlier(s, shooter, streams->shots.View());
            if (kept.size() >= MostKept) kept.clear();
            kept.emplace(key, earlier);
            return earlier;
        }

    } // namespace

    // The spawn gates over the whole recording, looked for again only as a recording still being made grows.
    std::span<const Playback::GateChange> GateChangesOf(const Snapshot& s) {
        static std::weak_ptr<const Streams> foundIn;
        static std::size_t foundUpTo = 0;
        static std::vector<Playback::GateChange> changes;
        if (!s.streams) return {};
        const auto objective = s.streams->Objective().View();
        if (foundIn.lock() == s.streams && foundUpTo == objective.size()) return changes;
        changes = Playback::GateChanges(objective);
        foundIn = s.streams;
        foundUpTo = objective.size();
        return changes;
    }

    void TrailPawn(const Snapshot& s, const Player& player, const FightPose::Track& track, double clock, FightEyes& eyes, float share) {
        eyes.at.z += EyesTrailing(track, clock) * share;
        if (!track.own) return;
        const Math::Vec3 behind = EyesAfterThrows(s, SlotOfPlayer(s, player.id), track, ActionsLead(s, player.id), clock) * share;
        eyes.at.x += behind.x;
        eyes.at.y += behind.y;
        eyes.at.z += behind.z;
    }

    std::optional<RecordedView> RecordedViewAt(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& player, double clock) {
        if (!player.local || s.replay || !s.streams) return std::nullopt;
        const auto kept = OwnViewAt(s.streams->OwnCamera().View(), static_cast<float>(clock));
        const int target = kept && kept->target != NoStreamPlayer ? PlayerOfSlot(s, kept->target) : 0;
        if (!target) return std::nullopt;

        FightAim::Aim aim{};
        if (!(kept->flags & OwnCameraWholeTurn)) {
            const auto track = tracks.find(player.id);
            const auto looked = track == tracks.end() ? std::nullopt : FightAim::KeptAt(track->second, clock);
            if (!looked) return std::nullopt;
            aim = *looked;
        }
        constexpr float DegreesPerStep = 360.0f / AimUnitsPerTurn;
        RecordedView view{FightView::ThroughEyes({kept->x, kept->y, kept->z}, aim.yaw + kept->yaw * DegreesPerStep, aim.pitch + kept->pitch * DegreesPerStep), target, (kept->flags & OwnCameraOutside) != 0};
        FightView::Turn(view.camera, 0, 0, kept->roll * DegreesPerStep);
        view.camera.fieldOfView = kept->fieldOfView;
        return view;
    }

    std::optional<FightView::Camera> OwnEyesCamera(const Snapshot& s, const std::map<int, FightPose::Track>& tracks, const Player& player, double clock) {
        if (const auto recorded = RecordedViewAt(s, tracks, player, clock); recorded && recorded->target == player.id && !recorded->outsideEyes) return recorded->camera;
        auto eyes = EyesAt(tracks, player, clock);
        if (!eyes) return std::nullopt;
        AddRecoil(s, player, clock, HandMovesAt(s, tracks, player, clock), *eyes);
        const double acting = clock + ActionsLead(s, player.id);
        const ViewWhileFiring firing = WhileFiringAt(s, player, acting, false);
        eyes->at.z += firing.eyeShift;
        TrailPawn(s, player, tracks.at(player.id), clock, *eyes);
        auto camera = FightView::ThroughEyes(eyes->at, eyes->yaw, eyes->pitch);
        camera.fieldOfView += firing.fieldOfView;
        Shake(camera, ShakeOfEyes(s, tracks, player.id, clock, false, false));
        camera.fieldOfView = ScopeAt(s, player, acting, false).Narrowed(camera.fieldOfView);
        return camera;
    }

    FightPicture TakePicture(const Snapshot& s, const Fight& fight, BarFades& fades, const FightView::Camera& camera, double clock, int watching, bool mayLoad, int sideOf, float handsLowered, bool drawnNext) {
        Crew::Job::Wake();
        for (KeptStands& kept : standsInPicture)
            kept.stands.clear();
        const Player* watched = watching ? PlayerById(s, watching) : nullptr;
        const double othersEarlier = watched && asTheySawIt.load(std::memory_order_relaxed) ? SeenEarlier(s, *watched) : 0;
        // When a body is shown: everyone but the watched player as early as the watched player's game had them.
        const auto bodyClock = [&](int id) { return id == watching ? clock : clock - othersEarlier; };
        const auto tracks = FightTracks(s, fight);
        FightPicture picture{camera, clock};
        picture.othersEarlier = othersEarlier;
        const auto danceOf = [](const ChampionAssets::Look& look, const FightPose::Doings& doings, double acting) {
            const auto dance = FightPose::EmoteAt(doings, static_cast<float>(acting));
            return dance && dance->emote ? ChampionAssets::ReadEmote(look, dance->emote) : nullptr;
        };
        auto eyes = watching ? EyesAt(tracks, KnownPlayer(s, watching), clock) : std::nullopt;
        if (eyes) {
            const auto& lives = KnownPlayer(s, watching).lives;
            picture.watching = watching;
            picture.watchedDead = eyes->held && std::none_of(lives.begin(), lives.end(), [clock](const Life& life) { return life.start <= clock && clock <= life.end; });
        }
        // Teammates of whoever's view this is show through walls, and opponents only where they can be seen unless the setting says otherwise.
        // With no team to go by, as in a replay's free camera, everyone does.
        const Player* viewer = PlayerById(s, picture.watching);
        const Player* side = viewer ? viewer : PlayerById(s, sideOf);
        const int viewersTeam = side ? side->team : LocalTeam(s);
        // Everyone at the moment, but everyone other than the watched player that much earlier.
        struct Found {
            const Player* player = nullptr;
            std::optional<FightPose::Track> dead;
            std::optional<FightWalker> walker;
        };

        std::vector<Found> found;
        for (const auto& [id, player] : s.players)
            found.push_back({&player});
        std::optional<FightView::Hands> hands;
        std::vector<ChampionAssets::AbilityShots> weapons;
        // The crew finds and poses the bodies while this thread places the camera, for showLiving to find their stands kept
        // (StandInPicture). Most often no body of the watched player's is drawn, but their hands.
        const auto find = [&](Found& each) {
            const Player& player = *each.player;
            const int id = player.id;
            const double shownAt = bodyClock(id);
            each.dead = DeadBodyOf(s, fight, player, shownAt, mayLoad);
            const auto track = tracks.find(id);
            if (each.dead || track == tracks.end() || HiddenWhileFightRuns(s, fight, player)) return;
            each.walker = ShownBodyAt(track->second, static_cast<float>(shownAt), id == watching);
            if (!each.walker || id == watching) return;
            const auto look = LookOf(player);
            const auto model = ChampionAssets::Read(look).model;
            if (!model || (each.walker->mayBeOnPawn && PossessedAt(player, track->second, shownAt)) || FightPose::PolymorphAt(track->second, shownAt) || FightPose::MountedSince(track->second, shownAt)) return;
            const auto doings = DoingsOf(s, id);
            const double lead = ActionsLead(s, id);
            const auto emote = danceOf(look, doings, shownAt + lead);
            StandInPicture(*model, track->second, doings, id, shownAt, each.walker->yaw, each.walker->pitch, emote.get(), lead);
        };
        HandMoves handMoves;
        constexpr std::size_t Others = 5;
        // The camera waits for the hands' moves.
        Crew::Job finding(
            found.size() + Others,
            [&](std::size_t index, std::size_t) {
                switch (index) {
                    case 0:
                        if (viewer && !picture.watchedDead) handMoves = HandMovesAt(s, tracks, *viewer, clock);
                        return;
                    case 1:
                        if (watched && !picture.watchedDead) hands = HandsAt(s, *watched, tracks, clock, mayLoad);
                        return;
                    case 2:
                        picture.notices = TakeKillNotices(s, fight, picture, viewersTeam);
                        return;
                    case 3:
                        picture.top = TakeTop(s, fight, clock);
                        return;
                    case 4:
                        if (mayLoad) weapons = FightWeapons(s, fight, clock);
                        return;
                    default:
                        find(found[index - Others]);
                }
            },
            1);
        std::map<int, FightPose::Track> dead;
        const auto takeFound = [&] {
            finding.Finish();
            for (Found& each : found) {
                const int id = each.player->id;
                if (each.dead) {
                    dead.emplace(id, std::move(*each.dead));
                    fades.shown.erase(id);
                } else if (each.walker) {
                    picture.walkers.emplace(id, *each.walker);
                }
            }
        };
        Position viewerEye{};
        // What the watched player's own camera hides by CheckPenetration: whether it runs, their body below half zoom.
        bool penetrates = false, ownHidden = false, mounted = false;
        int viewTarget = 0; // Whose pawn the camera goes with.
        ScopeView scope;
        if (watching) {
            const auto& player = KnownPlayer(s, watching);
            if (eyes) {
                viewerEye = eyes->at;
                if (mayLoad) ChampionAssets::RequestHands({player.profile, player.skin, player.weaponSkin, player.champion});
                const double acting = clock + ActionsLead(s, watching);
                // Read ahead of their first use, so the camera knows at once where to stand.
                if (const PlayerStreams* streams = mayLoad ? s.StreamsOf(watching) : nullptr)
                    if (const auto* loadout = LastAt(streams->loadout.View(), static_cast<float>(clock))) ChampionAssets::RequestDeviceViews(loadout->devices);
                auto recorded = RecordedViewAt(s, tracks, player, clock);
                if (picture.watchedDead) {
                    const Player* mate = TakeDeadView(s, tracks, dead, player, clock, mayLoad, takeFound, picture);
                    if (recorded) {
                        const Player& target = KnownPlayer(s, recorded->target);
                        mate = target.team == player.team && target.id != player.id ? &target : nullptr;
                    }
                    if (mate) {
                        viewTarget = mate->id;
                        picture.spectating = PlayerName(*mate);
                    }
                } else {
                    if (recorded && recorded->target != watching) recorded.reset();
                    LivingView view = LivingViewAt(s, tracks, player, clock, mayLoad, [&] {
                        finding.FinishFirst();
                        return handMoves;
                    });
                    picture.camera = view.camera;
                    picture.heldOut = std::move(view.heldOut);
                    // The recording has them in their eyes from the moment the camera sets off for them.
                    const auto cameFrom = recorded && !recorded->outsideEyes && view.outside ? RecordedViewAt(s, tracks, player, clock - CameraMoveSteps / 60.0) : std::nullopt;
                    picture.outsideEyes = recorded ? recorded->outsideEyes || (cameFrom && cameFrom->outsideEyes) : view.outside;
                    picture.lensShown = view.lensShown;
                    viewTarget = watching;
                    penetrates = true;
                    mounted = view.mounted;
                    ownHidden = view.ownHidden;
                    eyes = view.eyes;
                }
                picture.deathScreen = DeathScreenAt(s, player, clock, picture.watchedDead, dead.contains(watching));

                const FightPose::ViewShake shake = ShakeOfEyes(s, tracks, watching, clock, picture.outsideEyes, mayLoad);
                Shake(picture.camera, shake);
                picture.hudShake = {shake.hudRight, shake.hudDown};
                if (!picture.watchedDead && !picture.outsideEyes) {
                    scope = ScopeAt(s, player, acting, mayLoad);
                    picture.camera.fieldOfView = scope.Narrowed(picture.camera.fieldOfView);
                    picture.scope = scope.overlay;
                    picture.sniper = scope.sniper;
                }
                // They stay up on the death screen, until the camera goes to a teammate.
                if (picture.spectating.empty()) {
                    TakeUltimateScenes(s, fight, tracks, player, *eyes, clock, mayLoad, picture);
                    picture.energy = EnergyAt(s, player, clock);
                    picture.gauge = GaugeAt(s, player, clock, mayLoad);
                }
                if (recorded) {
                    recorded->camera.desaturation = picture.camera.desaturation;
                    picture.camera = recorded->camera;
                }
                picture.camera.aspect = camera.aspect;
            }
        }

        if (!picture.watchedDead) takeFound();
        const int ownEyes = picture.watching && !picture.watchedDead && !picture.outsideEyes ? picture.watching : 0;
        const auto ownBody = ownEyes ? picture.walkers.extract(watching) : decltype(picture.walkers)::node_type{};
        const Position cameraEye = FightView::EyeOf(picture.camera);
        const auto hiddenByCamera = [&](int id, const Position& body, const ChampionAssets::Look& look, double shownAt) {
            constexpr double CheckRadius = 15, MountedTimes = 3.25, Farthest = 250;
            if (!penetrates) return false;
            if (id == picture.watching && ownHidden) return true;
            if (std::hypot(cameraEye.x - body.x, cameraEye.y - body.y) > Farthest) return false;
            const auto track = tracks.find(id);
            const bool rides = track != tracks.end() && FightPose::MountedSince(track->second, shownAt);
            const auto mount = rides ? ChampionAssets::ReadMount(look, KnownPlayer(s, id).mountSkin) : nullptr;
            return PenetratedBy(cameraEye, CheckRadius * (mounted ? MountedTimes : 1), body, ChampionAssets::Read(look).model.get(), mount.get());
        };
        // Behind what these eyes need at once, ahead of the rest of this picture's asks. The killcam's view asks for its
        // champions and hands itself (KillcamReadied).
        if (mayLoad) PreloadMatch(s, fight, FightView::EyeOf(picture.camera), clock, !fight.showsEveryone);
        std::vector<ChampionAssets::Look> notLoaded;
        picture.camera.viewersTeam = (std::max)(viewersTeam, 0);
        const bool enemiesShow = enemiesThroughWalls.load(std::memory_order_relaxed);
        // A stealthed opponent the eyes can't see isn't there for them: no body, outline, bar or effect on it.
        const auto unseenFrom = [&](const Position& eye, int id, const Position& at, double when) { return viewer && StealthSeenBy(s, KnownPlayer(s, id), viewer, viewersTeam, eye, at, when).hidden; };
        std::erase_if(picture.walkers, [&](const auto& entry) { return unseenFrom(viewerEye, entry.first, entry.second.at, bodyClock(entry.first)); });
        // Asked of a moment gone by, whose answer may not change as the eyes move on.
        const auto unseenAt = [&](int id, const Position& at, double when) {
            const auto eyes = viewer ? EyesAt(tracks, *viewer, when) : std::nullopt;
            return unseenFrom(eyes ? eyes->at : viewerEye, id, at, when);
        };
        TakeSights(s, picture, fades, viewersTeam, sideOf);
        Outlines outlines(s, picture, viewTarget, viewersTeam, enemiesShow, fades);
        // What one player's body adds to the picture: the pawn they possess and what they ride too, and their shadow.
        struct BodyShown {
            std::vector<FightView::Actor> actors;
            std::vector<FightView::Piece> pieces;
            std::vector<Effects::Placement> effects;
            std::vector<ChampionAssets::Look> notLoaded;
        };

        const bool dropShadows = Quality::Effective().dropShadows;
        const auto showDyingPawn = [&](const Player& player, const ChampionAssets::Model& own, double shownAt, double killedAt, BodyShown& out) {
            const auto track = tracks.find(player.id);
            if (track == tracks.end()) return;
            const auto possessed = DyingPawnAt(player, own, track->second, shownAt, killedAt);
            const auto pawn = possessed ? PawnStandAt(s, player, track->second, *possessed, shownAt) : std::nullopt;
            if (!pawn || !pawn->pose.count) return;
            FightView::Actor actor{pawn->where, pawn->yaw, 0, ViewTeamColor(s, player, viewersTeam), possessed->pawn};
            actor.pose = pawn->pose;
            FightPose::AddClipSettings(pawn->model->clipSettings, actor.pose, actor.settings.body, actor.settings.weapon);
            actor.ring = false;
            if (dropShadows) PlaceDropShadow(actor, track->second, track->second.points[possessed->span.last].at, mayLoad, out.effects);
            out.actors.push_back(std::move(actor));
        };
        const auto showLiving = [&](int id, const FightWalker& walker, BodyShown& out) {
            const Player& player = KnownPlayer(s, id);
            // How they go and what is done to them at shownAt, what they do at acting.
            const double shownAt = bodyClock(id), lead = ActionsLead(s, id), acting = shownAt + lead;
            // On a pawn they possess the player is two bodies: the pawn where their points have it, and their own where it
            // stood when they left it, held in their ultimate.
            if (const auto track = walker.mayBeOnPawn ? tracks.find(id) : tracks.end(); track != tracks.end())
                if (const auto possessed = PossessedAt(player, track->second, shownAt)) {
                    constexpr std::size_t Ultimate = 3;
                    const FightView::Actor shown{{}, 0, 0, ViewTeamColor(s, player, viewersTeam), possessed->pawn};
                    const auto pawn = PawnStandAt(s, player, track->second, *possessed, shownAt);
                    if (pawn && !hiddenByCamera(0, pawn->place, possessed->pawn, shownAt)) {
                        FightView::Actor actor = shown;
                        actor.where = pawn->where;
                        actor.yaw = pawn->yaw;
                        actor.pitch = pawn->pitch;
                        actor.pose = pawn->pose;
                        if (pawn->model) FightPose::AddClipSettings(pawn->model->clipSettings, actor.pose, actor.settings.body, actor.settings.weapon);
                        actor.outline = outlines.OfPlayer(player, actor.where, walker.inSight, shownAt);
                        actor.ring = id != viewTarget;
                        if (ChampionAssets::Read(actor.look).status == ChampionAssets::Status::Loading) out.notLoaded.push_back(actor.look);
                        const auto relation = id == picture.watching ? Effects::Relation::Owner : player.team == (viewersTeam >= 0 ? viewersTeam : 0) ? Effects::Relation::Friendly : Effects::Relation::Enemy;
                        if (const PlayerStreams* streams = s.StreamsOf(id)) PlaceBreath(streams->shots.View(), id, *possessed, *pawn, track->second.points[possessed->span.first].at, static_cast<float>(acting), relation, mayLoad, out.effects);
                        if (dropShadows) PlaceDropShadow(actor, track->second, shownAt, mayLoad, out.effects);
                        out.actors.push_back(std::move(actor));
                    }
                    if (const TrackRecord* stood = possessed->span.body; stood && !hiddenByCamera(0, {stood->x, stood->y, stood->z}, LookOf(player), shownAt)) {
                        FightView::Actor actor = shown;
                        actor.where = {stood->x, stood->y, stood->z};
                        actor.yaw = static_cast<float>(stood->yaw);
                        actor.look = LookOf(player);
                        actor.player = id;
                        actor.outline = outlines.OfBodyLeft(player, actor.where);
                        const auto doings = DoingsOf(s, id);
                        const auto use = FightPose::LatestUse(doings.abilities[Ultimate], stood->at);
                        actor.pose = FightPose::HeldIn(*possessed->own, Ultimate, static_cast<float>(acting) - (use ? use->start : stood->at));
                        actor.settings = FightPose::ScriptedSettings(player.champion, doings, acting, false, [&] { return HeldMagazine(s, player, acting); });
                        FightPose::AddStanceSettings(possessed->own->moves.abilities, doings, stood->at, possessed->own->body.get(), possessed->own->weapon.get(), actor.settings);
                        if (dropShadows) PlaceDropShadow(actor, track->second, stood->at, mayLoad, out.effects);
                        out.actors.push_back(std::move(actor));
                    }
                    return;
                }
            // The mount under a hidden player and the effects on them stay (TgPawn.GetMeshVisibilityStateThisTick is only of
            // their own mesh), so the body is posed for those to hang on.
            const bool hidden = hiddenByCamera(id, walker.at, LookOf(player), shownAt);
            if (id == picture.watching && hidden) {
                // On the way back into the eyes the game hides what hangs on their mesh as well (SetMeshVisibility).
                picture.ownSocketsHidden = picture.lensShown;
                picture.lensShown = true;
            }
            // Anyone may be looked through next, and a device read late would show its first use from the eyes.
            if (mayLoad)
                for (const auto& stream : DoingsOf(s, id).abilities) {
                    if (const auto* last = LastAt(stream, static_cast<float>(clock))) ChampionAssets::RequestDeviceViews({&last->device, 1});
                    const auto next = std::upper_bound(stream.begin(), stream.end(), static_cast<float>(clock), [](float at, const AbilityRecord& record) { return at < record.at; });
                    if (next != stream.end()) ChampionAssets::RequestDeviceViews({&next->device, 1});
                }
            FightView::Actor actor{walker.at, walker.yaw, walker.pitch, ViewTeamColor(s, player, viewersTeam), {player.profile, player.skin, player.weaponSkin, player.champion}};
            actor.outline = outlines.OfPlayer(player, walker.at, walker.inSight, shownAt);
            actor.riderHidden = hidden;
            actor.player = id;
            if (const auto track = tracks.find(id); track != tracks.end()) actor.lit = LightFadeOf(track->second, id, shownAt);
            actor.stealth = StealthSeenBy(s, player, viewer, viewersTeam, viewerEye, walker.at, shownAt).look;
            const auto loaded = ChampionAssets::Read(actor.look);
            if (loaded.model) showDyingPawn(player, *loaded.model, shownAt, DBL_MAX, out);
            actor.ring = id != viewTarget;
            // Polymorphed, the game draws another body in their place, where their own stood on the floor, until they die:
            // TgPawn.PlayDying ends the polymorph's look before the death plays.
            if (const auto track = tracks.find(id); track != tracks.end())
                if (const auto polymorph = FightPose::PolymorphAt(track->second, shownAt)) {
                    const ChampionAssets::Look shape = PolymorphShape(s, player, *polymorph);
                    const auto shaped = ChampionAssets::Read(shape);
                    if (shaped.status == ChampionAssets::Status::Loading) out.notLoaded.push_back(shape);
                    if (shaped.model && loaded.model) {
                        const auto stand = FightPose::ChoosePolymorphed(*shaped.model, track->second, id, shownAt, walker.yaw);
                        actor.look = shape;
                        actor.pose = stand.pose;
                        actor.yaw = stand.yaw;
                        actor.pitch = 0;
                        actor.where.z += shaped.model->Feet() - loaded.model->Feet();
                        if (dropShadows && !hidden) PlaceDropShadow(actor, track->second, shownAt, mayLoad, out.effects);
                        out.actors.push_back(std::move(actor));
                        return;
                    }
                }
            if (const auto track = tracks.find(id); loaded.model && track != tracks.end()) {
                const auto doings = DoingsOf(s, id);
                actor.settings = FightPose::ScriptedSettings(player.champion, doings, acting, false, [&] { return HeldMagazine(s, player, acting); });
                FightPose::AddStanceSettings(loaded.model->moves.abilities, doings, shownAt, loaded.model->body.get(), loaded.model->weapon.get(), actor.settings);
                // Every equipped dance, so that one is there when it starts, and the mount ahead of the next ride.
                if (const auto* equipped = mayLoad ? LastAt(doings.emotes, static_cast<float>(clock)) : nullptr)
                    for (const int item : equipped->items)
                        ChampionAssets::RequestEmote(actor.look, item);
                if (mayLoad) ChampionAssets::RequestMount(actor.look, player.mountSkin);
                const auto mount = ChampionAssets::ReadMount(actor.look, player.mountSkin);
                const auto saddle = mount ? FightPose::SaddleChangeAt(*mount, track->second, shownAt) : std::nullopt;
                if (const auto riding = mount ? FightPose::Ride(*mount, track->second, shownAt) : std::nullopt) {
                    actor.pose = riding->rider;
                    actor.yaw = riding->yaw;
                    actor.clips = mount->riderClips;
                    actor.mount = mount;
                    actor.mountPose = riding->mount;
                    if (saddle) {
                        const auto& stood = StandInPicture(*loaded.model, track->second, doings, id, shownAt, walker.yaw, walker.pitch, nullptr, lead);
                        FightPose::TakeOver(actor.pose, {loaded.model->clips, mount->onFoot, stood.pose, saddle->share});
                    }
                }
                if (!actor.pose.count) {
                    const auto emote = danceOf(actor.look, doings, acting);
                    const auto& stand = StandInPicture(*loaded.model, track->second, doings, id, shownAt, walker.yaw, walker.pitch, emote.get(), lead);
                    actor.pose = stand.pose;
                    actor.yaw = stand.yaw;
                    if (stand.danced) actor.clips = emote->clips;
                    if (stand.inUltimateForm && loaded.model->ultimateForm) {
                        actor.body = loaded.model->ultimateForm->body;
                        actor.clips = loaded.model->ultimateForm->clips;
                    }
                    if (const auto rode = saddle && !actor.clips ? FightPose::Ride(*mount, track->second, saddle->before) : std::nullopt) FightPose::TakeOver(actor.pose, {mount->riderClips, mount->inSaddle, rode->rider, saddle->share});
                    if (const auto ride = hidden || stand.danced || stand.inUltimateForm ? std::nullopt : RideAt(*loaded.model, doings, stand.pose, walker.at, stand.yaw, acting)) {
                        out.pieces.push_back(*ride);
                        out.pieces.back().color = actor.color;
                        out.pieces.back().outline = actor.outline;
                    }
                }
                if (!actor.clips) FightPose::AddClipSettings(loaded.model->clipSettings, actor.pose, actor.settings.body, actor.settings.weapon);
                if (dropShadows && !hidden) PlaceDropShadow(actor, track->second, shownAt, mayLoad, out.effects);
                if (const auto feigned = loaded.model->fallsToPieces ? LastFeignedDeath(s, id, shownAt) : std::nullopt; feigned && shownAt < feigned->endsAt) FallToPieces(actor, out.notLoaded);
            } else if (loaded.status == ChampionAssets::Status::Loading) {
                out.notLoaded.push_back(actor.look);
            }
            out.actors.push_back(std::move(actor));
        };

        // The dead have no icon to click, and no camera is kept out of them, as nothing touches them any more.
        const auto showDead = [&](int id, const FightPose::Track& track, BodyShown& out) {
            const Player& player = KnownPlayer(s, id);
            const double shownAt = bodyClock(id), lead = ActionsLead(s, id), killedAt = track.fall->killedAt;
            if (shownAt >= track.fall->hiddenAt) return;
            const auto body = ShownBodyAt(track, static_cast<float>(shownAt), id == picture.watching);
            if (!body) return;
            FightView::Actor actor{body->at, body->yaw, 0, ViewTeamColor(s, player, viewersTeam), LookOf(player)};
            const auto loaded = ChampionAssets::Read(actor.look);
            if (loaded.status == ChampionAssets::Status::Loading) out.notLoaded.push_back(actor.look);
            if (!loaded.model) return;
            showDyingPawn(player, *loaded.model, shownAt, killedAt, out);
            const auto doings = DoingsOfDead(s, track);
            const auto& stand = StandInPicture(*loaded.model, track, doings, id, shownAt, body->yaw, body->pitch, nullptr, lead);
            actor.pose = stand.pose;
            actor.yaw = stand.yaw;
            actor.settings = FightPose::ScriptedSettings(player.champion, doings, killedAt + lead, false, [&] { return HeldMagazine(s, player, killedAt); });
            FightPose::AddStanceSettings(loaded.model->moves.abilities, doings, killedAt, loaded.model->body.get(), loaded.model->weapon.get(), actor.settings);
            FightPose::AddClipSettings(loaded.model->clipSettings, actor.pose, actor.settings.body, actor.settings.weapon);
            actor.outline = outlines.OfPlayer(player, actor.where, true, shownAt, killedAt);
            actor.ring = false;
            actor.player = id;
            actor.lit = LightFadeOf(track, id, shownAt);
            if (dropShadows) PlaceDropShadow(actor, track, shownAt, mayLoad, out.effects);
            if (loaded.model->fallsToPieces) FallToPieces(actor, out.notLoaded);
            out.actors.push_back(std::move(actor));
        };

        // Also behind a scope, which hides the weapon but not where its shots leave.
        if (ownEyes && mayLoad) ChampionAssets::RequestHands({viewer->profile, viewer->skin, viewer->weaponSkin, viewer->champion});
        // A scope's overlay hides the weapon, as the game's does; aiming down sights keeps it.
        if (ownEyes && hands && !picture.scope) {
            picture.hands = std::move(hands);
            picture.hands->fieldOfView += scope.lensShift;
            picture.hands->lowered = handsLowered;
            picture.hands->stealth = StealthSeenBy(s, *viewer, viewer, viewer->team, viewerEye, viewerEye, clock).look;
        }
        const auto ownHands = picture.hands ? ChampionAssets::ReadHands(picture.hands->look).hands : nullptr;
        const auto ownSocketAt = [&](const std::string& socket, double moment, bool keep, bool behindEyes) -> std::optional<Position> {
            // Now, it is where the picture draws the weapon, kicks and all.
            const bool drawn = moment == clock && ownHands && ownHands->clips && HasSocket(ownHands.get(), socket);
            if (!drawn) return OwnSocketAtMoment(s, *viewer, tracks, socket, moment, keep, behindEyes);
            const FightView::Hands& hands = *picture.hands;
            return SocketThroughEyes(picture.camera, *ownHands, hands.fieldOfView, hands.pose, ownHands->sockets.at(socket), nullptr, hands.lowered, nullptr, behindEyes);
        };

        // The bodies come first. What doesn't look at them goes on after that, beside what does. Each part keeps what it places
        // to itself: how effects lie over each other goes by their order.
        std::vector<BodyShown> bodiesShown(picture.walkers.size() + dead.size());
        std::vector<std::function<void()>> toShow;
        for (const auto& [id, walker] : picture.walkers)
            toShow.push_back([&, &id = id, &walker = walker, &out = bodiesShown[toShow.size()]] { showLiving(id, walker, out); });
        for (const auto& [id, track] : dead)
            toShow.push_back([&, &id = id, &track = track, &out = bodiesShown[toShow.size()]] { showDead(id, track, out); });
        toShow.push_back([&] { TakeMapState(s, picture, viewersTeam, mayLoad); });
        const std::size_t bodyParts = toShow.size();
        std::vector<FightShots> shots(tracks.size() + 1);
        if (s.streams) {
            auto out = shots.begin();
            for (const auto& [id, track] : tracks)
                toShow.push_back([&, &id = id, &track = track, &out = *out++] { out = ShotsAt(s, fight, clock, tracks, id, track, viewersTeam, picture.watching, ownEyes, ownHands.get(), picture.scope.has_value(), ownSocketAt, unseenAt, outlines); });
            toShow.push_back([&] { shots.back() = ServerShotsAt(s, fight, clock, viewersTeam, picture.watching, unseenAt, outlines); });
        }
        std::vector<Effects::Placement> marks, onMap, bursts, ofDeaths;
        toShow.push_back([&] {
            PlaceMarks(s, fight, clock, picture.watching, viewersTeam, fades.atOnce, mayLoad, marks);
            MapEffects::Place(s.map, picture.camera, clock, GateChangesOf(s), viewersTeam, mayLoad, onMap);
            for (const auto& [id, track] : tracks) {
                const auto fallen = dead.find(id);
                const Player& player = KnownPlayer(s, id);
                if (HiddenWhileFightRuns(s, fight, player)) continue;
                PlacePolymorphBursts(s, fallen == dead.end() ? track : fallen->second, player, viewersTeam, picture, mayLoad, bursts);
                PlacePortalBursts(track, player, viewersTeam, picture, mayLoad, bursts);
            }
        });
        toShow.push_back([&] { TakeHud(s, fight, tracks, picture); });
        toShow.push_back([&] { TakeNumbers(s, fight, tracks, picture); });
        toShow.push_back([&] { PlaceDeathEffects(s, dead, viewersTeam, picture, mayLoad, ofDeaths); });
        const auto run = [](const std::vector<std::function<void()>>& parts) { return [&parts](std::size_t index, std::size_t) { parts[index](); }; };
        Crew::Job showing(toShow.size(), run(toShow), bodyParts);
        showing.FinishFirst();
        const auto add = [](auto&& from, auto& to) { std::ranges::move(from, std::back_inserter(to)); };
        std::vector<Effects::Placement> pawnEffects;
        picture.actors.reserve(bodiesShown.size());
        for (BodyShown& body : bodiesShown) {
            add(body.actors, picture.actors);
            add(body.pieces, picture.pieces);
            add(body.effects, pawnEffects);
            add(body.notLoaded, notLoaded);
        }
        // Seen from behind, the watched player is a model like any other, with no bar or icon of their own.
        picture.walkers.erase(picture.watching);

        // Everyone drawn as a body, the watched player too while the camera stands behind them, as for Androxus's Reversal.
        std::map<int, FightWalker> bodies = picture.walkers;
        if (picture.watching && picture.outsideEyes) {
            const auto self = std::find_if(picture.actors.begin(), picture.actors.end(), [&picture](const FightView::Actor& actor) { return actor.player == picture.watching; });
            if (self != picture.actors.end()) bodies.emplace(picture.watching, FightWalker{self->where, self->yaw, self->pitch});
        }
        // The dead still wear what outlasts them, and what ended with them plays out.
        std::map<int, FightWalker> wearing = bodies;
        for (const FightView::Actor& actor : picture.actors)
            if (dead.contains(actor.player)) wearing.emplace(actor.player, FightWalker{actor.where, actor.yaw});

        // Until all of it is done no actor joins the picture, as it looks at those in it. The longest come first.
        std::vector<std::function<void()>> parts;
        std::vector<FightView::Actor> pieces;
        std::vector<Effects::Placement> onWeapon;
        const bool armed = ownHands && ownHands->clips && tracks.contains(viewer->id);
        parts.push_back([&] {
            TakePieces(s, fight, tracks, bodies, picture, viewersTeam, outlines, mayLoad, pieces, notLoaded);
            if (!armed) return;
            // After the pieces, which tell what is left of a shield the weapon draws.
            WeaponPlacing place{s, *viewer, tracks, picture, *ownHands, mayLoad, onWeapon};
            PlaceHandEffects(place, handMoves.plays);
        });
        std::vector<Effects::Placement> onScreen;
        FightView::Darkness darkness;
        if (viewer && !picture.watchedDead)
            parts.push_back([&] {
                if (ownBody) PlaceGlowRoundEyes(s, ownBody.mapped(), tracks.at(ownBody.key()), picture, mayLoad, onScreen);
                darkness = PlaceScreenEffects(s, *viewer, tracks, picture, mayLoad, onScreen);
            });
        std::vector<std::vector<Effects::Placement>> worn(wearing.size());
        if (s.streams) {
            auto wornBy = worn.begin();
            for (const auto& [id, walker] : wearing)
                parts.push_back([&, &id = id, &walker = walker, &out = *wornBy++] { PlaceWorn(s, id, walker, tracks, dead, bodies, picture, viewersTeam, mayLoad, out); });
        }
        Crew::Job placing(parts.size(), run(parts));
        if (drawnNext) FightView::DrawMapAhead(s.map, picture.clock, picture.camera, Palette::WindowBg, picture.points, picture.movers);
        placing.Finish();
        showing.Finish();

        std::size_t effectCount = marks.size() + pawnEffects.size() + onMap.size() + ofDeaths.size() + bursts.size() + picture.effects.size() + onWeapon.size() + onScreen.size();
        std::size_t actorCount = picture.actors.size() + pieces.size();
        for (const FightShots& fired : shots) {
            effectCount += fired.effects.size() + fired.onHands.size();
            actorCount += fired.posed.size();
        }
        for (const auto& each : worn)
            effectCount += each.size();
        std::vector<Effects::Placement> effects;
        effects.reserve(effectCount);
        picture.actors.reserve(actorCount);
        std::vector<HandEffect> onHands;
        for (FightShots& fired : shots) {
            add(fired.shapes, picture.shots);
            add(fired.posed, picture.actors);
            add(fired.notLoaded, notLoaded);
            add(fired.onHands, onHands);
            add(fired.effects, effects);
            add(fired.threats, picture.threats);
        }
        TakeThreats(s, tracks, picture);
        add(pieces, picture.actors);
        add(marks, effects);
        add(pawnEffects, effects);
        add(onMap, effects);
        add(ofDeaths, effects);
        add(bursts, effects);
        add(picture.effects, effects);
        for (auto& placed : worn)
            add(placed, effects);
        if (armed) {
            WeaponPlacing place{s, *viewer, tracks, picture, *ownHands, mayLoad, effects};
            for (const HandEffect& each : onHands)
                place(each.effect, each.age, each.activeFor, each.seed);
        }
        add(onWeapon, effects);
        add(onScreen, effects);
        picture.effects = std::move(effects);
        if (darkness.density > 0) {
            picture.camera.darkness = darkness;
            DarkenEffects(picture.camera, picture.effects);
        }
        if (drawnNext) FightView::SimulateAhead(s.map, picture.clock, picture.camera, picture.effects, picture.hands.has_value());
        std::erase_if(picture.actors, [](const FightView::Actor& actor) { return actor.riderHidden && !actor.mount; });
        TakeBars(s, picture, fades, outlines, enemiesShow, viewersTeam);
        if (picture.watching) TakeDeadMarks(s, dead, picture, viewersTeam);
        picture.camera.rings = showRings.load(std::memory_order_relaxed);
        if (mayLoad) RequestHudArt(s, clock);
        // After the map, which has to be up first. Walkers already leave out anyone hidden while
        // a fight runs, so no opponent's model is asked for before it can be drawn. A weapon says
        // nothing until a shot of theirs may be drawn, and all at once keeps the tool from having
        // to start again for the first shot of each.
        if (mayLoad && !notLoaded.empty()) ChampionAssets::Request(notLoaded);
        if (mayLoad) ChampionAssets::RequestAbilityShotStyles(weapons);
        if (mayLoad && picture.hud && picture.hud->weapon) ChampionAssets::RequestShotStyles(std::span(&picture.hud->weapon, 1));
        return picture;
    }

    namespace {
        // How far ahead what the middle of the picture shows is: the player nearest the middle, where the map leaves them
        // in view, and otherwise the map.
        float MiddleDistance(const FightPicture& picture) {
            constexpr double Nearest = 50;
            constexpr double Farthest = 10000;
            constexpr double MiddleOfHalfWidth = 0.3;
            constexpr double BodyRadius = 90;
            const Position eye = FightView::EyeOf(picture.camera);
            const Position ahead = ListenerOf(picture.camera).forward;
            const auto world = ShotFlight::WorldCollision();
            double closest = MiddleOfHalfWidth * std::tan(picture.camera.fieldOfView * std::numbers::pi / 360);
            double distance = 0;
            for (const auto& actor : picture.actors) {
                const Position to{actor.where.x - eye.x, actor.where.y - eye.y, actor.where.z - eye.z};
                const double along = to.x * ahead.x + to.y * ahead.y + to.z * ahead.z;
                if (along < Nearest) continue;
                // To the body's edge, so that someone large in the picture goes before someone far behind them.
                const double aside = (std::hypot(to.x - ahead.x * along, to.y - ahead.y * along, to.z - ahead.z * along) - BodyRadius) / along;
                if (aside >= closest || (world && world->Trace(eye, actor.where))) continue;
                closest = aside;
                distance = along;
            }

            if (distance > 0) return static_cast<float>(distance);
            const auto hit = world ? world->Trace(eye, {eye.x + ahead.x * Farthest, eye.y + ahead.y * Farthest, eye.z + ahead.z * Farthest}) : std::nullopt;
            return static_cast<float>(hit ? (std::max)(Nearest, hit->fraction * Farthest) : Farthest);
        }

        void FollowMiddle(float distance) {
            constexpr float Speed = 10;
            constexpr float Settled = 0.005f;
            const float ratio = photoAutoFocus > 0 ? distance / photoAutoFocus : 1;
            const float step = UiColor::Clamp01(Speed * ImGui::GetIO().DeltaTime);
            photoAutoFocus = photoAutoFocus <= 0 || std::abs(ratio - 1) < Settled ? distance : photoAutoFocus * std::pow(ratio, step);
        }

        void TakePhotoLook(FightPicture& picture) {
            FightView::Camera& camera = picture.camera;
            camera.outlines = camera.rings = false;
            camera.grade = {photoLook.exposure, photoLook.contrast, photoLook.saturation, photoLook.warmth, photoLook.vignette};
            if (photoLook.blur <= 0) {
                photoAutoFocus = 0;
                return;
            }

            // Both sliders have the play of the game's blur at their middle.
            FollowMiddle(MiddleDistance(picture));
            camera.focus = photoLook.focus > 0 ? photoLook.focus : photoAutoFocus;
            camera.blurRise = FightView::UsualBlurRise * 4 * photoLook.blur * photoLook.blur;
            camera.blurRadius = FightView::UsualBlurRadius * 2 * photoLook.blurRadius;
        }

    } // namespace

    void TakeFightPicture(const Snapshot& s, const Fight& fight) {
        fightCamera.fieldOfView = photoMode ? photoFieldOfView : FreeFieldOfView();
        // A clip is drawn through the plain view, so that is what its menu shows.
        if (ClipExport::Choosing(s) || !TakeDirectedPicture(s, fight)) fightPicture = TakePicture(s, fight, fightBarFades, fightCamera, fightClock, fightWatching, fightPictureShows, 0, 0, true);
        if (photoMode) TakePhotoLook(fightPicture);
        if (!photoMode && ClipExport::PictureAlone(s)) fightPicture.camera.outlines = fightPicture.camera.rings = false;
        // Eyes with nothing recorded near the moment go back to the free camera, still flying.
        if (fightWatching && !fightPicture.watching && !fightPicture.heardThrough) fightWatching = 0;
    }

} // namespace MatchLedger::Ui::Detail
